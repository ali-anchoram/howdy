#ifndef MATCHER_PROCESS_H_
#define MATCHER_PROCESS_H_

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <optional>
#include <thread>

#include <sys/types.h>
#include <sys/wait.h>

// The worker is the leader of a private process group. Only this waiter
// may signal or reap it; the password prompt can only request cancellation.
inline auto wait_for_matcher(pid_t worker,
                             std::chrono::steady_clock::time_point deadline,
                             const std::atomic<bool> &cancelled)
    -> std::optional<int> {
  using namespace std::chrono_literals;
  for (;;) {
    int status;
    const auto result = waitpid(worker, &status, WNOHANG);
    if (result == worker) {
      return status;
    }
    if (result == -1) {
      if (errno == EINTR) {
        continue;
      }
      return std::nullopt;
    }

    const auto now = std::chrono::steady_clock::now();
    if (cancelled.load() || now >= deadline) {
      // Include the capture and UI subprocesses, and don't depend on any
      // of them responding to SIGTERM. Never interpret cleanup as a match.
      kill(-worker, SIGKILL);
      while (waitpid(worker, &status, 0) == -1 && errno == EINTR) {
      }
      return std::nullopt;
    }
    std::this_thread::sleep_until(std::min(deadline, now + 20ms));
  }
}

#endif // MATCHER_PROCESS_H_
