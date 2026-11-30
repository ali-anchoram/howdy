#include "matcher_process.hh"

#include <cstdio>
#include <cstdlib>
#include <poll.h>
#include <unistd.h>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

static void require(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

static auto spawn_worker(int exit_code, int ready_fd = -1) -> pid_t {
  const auto pid = fork();
  require(pid >= 0, "fork failed");
  if (pid == 0) {
    if (setpgid(0, 0) != 0) {
      _exit(125);
    }
    if (ready_fd >= 0) {
      const auto descendant = fork();
      if (descendant < 0 ||
          (descendant == 0 && write(ready_fd, "R", 1) != 1)) {
        _exit(125);
      }
      for (;;) {
        pause();
      }
    }
    if (exit_code < 0) {
      raise(-exit_code);
    }
    _exit(exit_code);
  }
  if (setpgid(pid, pid) != 0 && errno != ESRCH) {
    require(false, "could not create worker process group");
  }
  return pid;
}

int main() {
  std::atomic<bool> cancelled{false};
  for (const int code : {0, 1, 11}) {
    const auto pid = spawn_worker(code);
    const auto status = wait_for_matcher(pid, Clock::now() + 2s, cancelled);
    require(status && WIFEXITED(*status) && WEXITSTATUS(*status) == code,
            "worker exit status was not preserved");
    require(!wait_for_matcher(pid, Clock::now() + 2s, cancelled),
            "unavailable exit status must not be treated as success");
  }

  const auto crashed = spawn_worker(-SIGKILL);
  const auto crash_status = wait_for_matcher(crashed, Clock::now() + 2s, cancelled);
  require(crash_status && WIFSIGNALED(*crash_status) &&
              WTERMSIG(*crash_status) == SIGKILL,
          "a signal death must not be reported as a normal exit");

  for (const bool cancel : {false, true}) {
    int pipe_fds[2];
    require(pipe(pipe_fds) == 0, "pipe failed");
    const auto pid = spawn_worker(0, pipe_fds[1]);
    close(pipe_fds[1]);
    pollfd read_end{pipe_fds[0], POLLIN, 0};
    char ready;
    require(poll(&read_end, 1, 1000) == 1 &&
                read(pipe_fds[0], &ready, 1) == 1 && ready == 'R',
            "worker did not start its descendant");

    cancelled = cancel;
    const auto deadline = Clock::now() + (cancel ? 5s : 100ms);
    require(!wait_for_matcher(pid, deadline, cancelled),
            "a cancelled or hung worker must not return a match");
    require(!cancel || Clock::now() < deadline,
            "cancellation waited for the worker deadline");
    int unused;
    require(waitpid(pid, &unused, WNOHANG) == -1 && errno == ECHILD,
            "worker was not reaped");
    require(poll(&read_end, 1, 1000) == 1 && (read_end.revents & POLLHUP),
            "a worker descendant retained the pipe after cleanup");
    close(pipe_fds[0]);
  }
}
