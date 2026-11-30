#include <cerrno>
#include <csignal>
#include <cstdlib>

#include <fcntl.h>
#include <glob.h>
#include <libintl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syslog.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include <INIReader.h>

#include <security/pam_appl.h>
#include <security/pam_ext.h>
#include <security/pam_modules.h>

#include "enter_device.hh"
#include "matcher_process.hh"
#include "main.hh"
#include "optional_task.hh"
#include <paths.hh>

const auto DEFAULT_TIMEOUT =
    std::chrono::duration<int, std::chrono::milliseconds::period>(100);
const auto MAX_RETRIES = 5;

#define S(msg) gettext(msg)

/**
 * Inspect the status code returned by the compare process
 * @param  pamh          The handle to interface directly with PAM
 * @param  status        The status code
 * @return               A PAM return code
 */
auto howdy_error(pam_handle_t *pamh, int status) -> int {
  // If the process has exited
  if (WIFEXITED(status)) {
    // Get the status code returned
    status = WEXITSTATUS(status);

    switch (status) {
    case CompareError::NO_FACE_MODEL:
      pam_syslog(pamh, LOG_NOTICE, "Failure, no face model known");
      break;
    case CompareError::TIMEOUT_REACHED:
      pam_syslog(pamh, LOG_ERR, "Failure, timeout reached");
      break;
    case CompareError::ABORT:
      pam_syslog(pamh, LOG_ERR, "Failure, general abort");
      break;
    case CompareError::TOO_DARK:
      pam_syslog(pamh, LOG_ERR, "Failure, image too dark");
      break;
    case CompareError::INVALID_DEVICE:
      pam_syslog(pamh, LOG_ERR,
                 "Failure, not possible to open camera at configured path");
      break;
    default:
      pam_syslog(pamh, LOG_ERR, "Failure, unknown error %d", status);
    }
  } else if (WIFSIGNALED(status)) {
    // We get the signal
    status = WTERMSIG(status);

    pam_syslog(pamh, LOG_ERR, "Child killed by signal %s (%d)",
               strsignal(status), status);
  }

  return PAM_AUTHINFO_UNAVAIL;
}

/**
 * Format the success message if the status is successful or log the error in
 * the other case
 * @param  pamh          The handle to interface directly with PAM
 * @param  username      Username
 * @param  status        Status code
 * @param  config        INI  configuration
 * @param  conv_function PAM conversation function
 * @return          Returns the conversation function return code
 */
auto howdy_status(pam_handle_t *pamh, char *username, int status,
                  const INIReader &config,
                  const std::function<int(int, const char *)> &conv_function)
    -> int {
  if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_SUCCESS) {
    return howdy_error(pamh, status);
  }

  if (!config.GetBoolean("core", "no_confirmation", true)) {
    // Construct confirmation text from i18n string
    std::string confirm_text(S("Identified face as {}"));
    std::string identify_msg =
        confirm_text.replace(confirm_text.find("{}"), 2, std::string(username));
    conv_function(PAM_TEXT_INFO, identify_msg.c_str());
  }

  pam_syslog(pamh, LOG_INFO, "Login approved");

  return PAM_SUCCESS;
}

/**
 * Check if Howdy should be enabled according to the configuration and the
 * environment.
 * @param  pamh   The handle to interface directly with PAM
 * @param  config INI configuration
 * @param  username Username
 * @return        Returns PAM_AUTHINFO_UNAVAIL if it shouldn't be enabled,
 * PAM_SUCCESS otherwise
 */
auto check_enabled(pam_handle_t *pamh, const INIReader &config,
                   const char *username) -> int {
  // Stop executing if Howdy has been disabled in the config
  if (config.GetBoolean("core", "disabled", false)) {
    pam_syslog(pamh, LOG_INFO, "Skipped authentication, Howdy is disabled");
    return PAM_AUTHINFO_UNAVAIL;
  }

  // Stop if we're in a remote shell and configured to exit
  if (config.GetBoolean("core", "abort_if_ssh", true)) {
    if (checkenv("SSH_CONNECTION") || checkenv("SSH_CLIENT") ||
        checkenv("SSH_TTY") || checkenv("SSHD_OPTS")) {
      pam_syslog(pamh, LOG_INFO,
                 "Skipped authentication, SSH session detected");
      return PAM_AUTHINFO_UNAVAIL;
    }
  }

  // Try to detect the laptop lid state and stop if it's closed
  if (config.GetBoolean("core", "abort_if_lid_closed", true)) {
    glob_t glob_result;

    // Get any files containing lid state
    int return_value =
        glob("/proc/acpi/button/lid/*/state", 0, nullptr, &glob_result);

    // GLOB_NOMATCH means there is no lid, which is normal on desktops
    if (return_value != 0 && return_value != GLOB_NOMATCH) {
      pam_syslog(pamh, LOG_ERR, "Failed to read files from glob: %d",
                 return_value);
      if (errno != 0) {
        pam_syslog(pamh, LOG_ERR, "Underlying error: %s (%d)", strerror(errno),
                   errno);
      }
    } else {
      for (size_t i = 0; i < glob_result.gl_pathc; i++) {
        std::ifstream file(std::string(glob_result.gl_pathv[i]));
        std::string lid_state;
        std::getline(file, lid_state, static_cast<char>(file.eof()));

        if (lid_state.find("closed") != std::string::npos) {
          globfree(&glob_result);

          pam_syslog(pamh, LOG_INFO,
                     "Skipped authentication, closed lid detected");
          return PAM_AUTHINFO_UNAVAIL;
        }
      }
    }
    globfree(&glob_result);
  }

  // pre-check if this user has face model file
  auto model_path = std::string(USER_MODELS_DIR) + "/" + username + ".dat";
  struct stat stat_;
  if (stat(model_path.c_str(), &stat_) != 0) {
    return PAM_AUTHINFO_UNAVAIL;
  }

  return PAM_SUCCESS;
}

/**
 * The main function, runs the identification and authentication
 * @param  pamh     The handle to interface directly with PAM
 * @param  flags    Flags passed on to us by PAM, XORed
 * @param  argc     Amount of rules in the PAM config (disregarded)
 * @param  argv     Options defined in the PAM config
 * @param  ask_auth_tok True if we should ask for a password too
 * @return          Returns a PAM return code
 */
auto identify(pam_handle_t *pamh, int flags, int argc, const char **argv,
              bool ask_auth_tok) -> int {
  INIReader config(CONFIG_FILE_PATH);

  // Error out if we could not read the config file
  if (config.ParseError() != 0) {
    pam_syslog(pamh, LOG_ERR, "Failed to parse the configuration file: %d",
               config.ParseError());
    return PAM_SYSTEM_ERR;
  }

  // Will contain the responses from PAM functions
  int pam_res = PAM_IGNORE;

  // Get the username from PAM, needed to match correct face model
  char *username = nullptr;
  pam_res = pam_get_user(pamh, const_cast<const char **>(&username), nullptr);
  if (pam_res != PAM_SUCCESS) {
    pam_syslog(pamh, LOG_ERR, "Failed to get username");
    return pam_res;
  }

  // Check if we should continue
  pam_res = check_enabled(pamh, config, username);
  if (pam_res != PAM_SUCCESS) {
    return pam_res;
  }

  Workaround workaround =
      get_workaround(config.GetString("core", "workaround", "off"));

  // Will contain PAM conversation structure
  struct pam_conv *conv = nullptr;
  const void **conv_ptr =
      const_cast<const void **>(reinterpret_cast<void **>(&conv));

  // Retrieve the PAM conversation structure
  pam_res = pam_get_item(pamh, PAM_CONV, conv_ptr);
  if (pam_res != PAM_SUCCESS) {
    pam_syslog(pamh, LOG_ERR, "Failed to acquire conversation");
    return pam_res;
  }

  // Wrap the PAM conversation function in our own, easier function
  auto conv_function = [conv](int msg_type, const char *msg_str) -> int {
    const struct pam_message msg = {.msg_style = msg_type, .msg = msg_str};
    const struct pam_message *msgp = &msg;

    struct pam_response res = {};
    struct pam_response *resp = &res;

    return conv->conv(1, &msgp, &resp, conv->appdata_ptr);
  };

  // Initialize gettext
  setlocale(LC_ALL, "");
  bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
  textdomain(GETTEXT_PACKAGE);

  if (config.GetBoolean("core", "detection_notice", true)) {
    if ((conv_function(PAM_TEXT_INFO, S("Attempting facial authentication"))) !=
        PAM_SUCCESS) {
      pam_syslog(pamh, LOG_ERR, "Failed to send detection notice");
    }
  }

  const auto timeout =
      std::clamp(config.GetInteger("core", "worker_timeout", 15), 1L, 120L);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(timeout);
  const auto matcher = config.Get("core", "matcher", "native");
  const bool legacy = matcher == "python";
  if (!legacy && matcher != "native") {
    pam_syslog(pamh, LOG_ERR, "Unknown face matcher configured");
    return PAM_AUTHINFO_UNAVAIL;
  }
  const char *program = legacy ? PYTHON_EXECUTABLE_PATH : NATIVE_MATCHER_PATH;
  char *const python_args[] = {const_cast<char *>(program),
                               const_cast<char *>("-E"), const_cast<char *>("-s"),
                               const_cast<char *>(COMPARE_PROCESS_PATH), username,
                               nullptr};
  char *const native_args[] = {const_cast<char *>(program), username, nullptr};
  pid_t child_pid;

  // Send worker output to stderr, as stdout can be a
  // protocol channel of the program using PAM (like polkit-agent-helper-1)
  posix_spawn_file_actions_t file_actions;
  int spawn_res = posix_spawn_file_actions_init(&file_actions);
  if (spawn_res != 0) {
    pam_syslog(pamh, LOG_ERR, "Can't initialize matcher file actions: %s",
               strerror(spawn_res));
    return PAM_AUTHINFO_UNAVAIL;
  }
  if (fcntl(STDERR_FILENO, F_GETFD) != -1) {
    spawn_res = posix_spawn_file_actions_adddup2(&file_actions, STDERR_FILENO,
                                                  STDOUT_FILENO);
  } else {
    spawn_res = posix_spawn_file_actions_addopen(
        &file_actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  }

  std::vector<std::string> env_vars;
  std::vector<char *> envp;
  if (legacy) {
    // The legacy GTK interface requires display and locale settings. The
    // native worker runs with no inherited environment.
    for (const char *name :
         {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_RUNTIME_DIR"}) {
      if (const char *value = getenv_value(name)) {
        env_vars.emplace_back(std::string(name) + "=" + value);
      }
    }
    for (const char *name : {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"}) {
      if (const char *value = getenv_value(name); value && is_safe_locale(value)) {
        env_vars.emplace_back(std::string(name) + "=" + value);
      }
    }
    envp.reserve(env_vars.size() + 1);
    for (auto &var : env_vars) {
      envp.push_back(var.data());
    }
  }
  envp.push_back(nullptr);

  if (spawn_res == 0) {
    posix_spawnattr_t attr;
    spawn_res = posix_spawnattr_init(&attr);
    if (spawn_res == 0) {
      spawn_res = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
      if (spawn_res == 0) {
        spawn_res = posix_spawnattr_setpgroup(&attr, 0);
      }
      if (spawn_res == 0) {
        spawn_res = posix_spawn(&child_pid, program, &file_actions, &attr,
                                legacy ? python_args : native_args, envp.data());
      }
      posix_spawnattr_destroy(&attr);
    }
  }
  posix_spawn_file_actions_destroy(&file_actions);

  // The spawn API returns the error code instead of setting errno.
  if (spawn_res != 0) {
    pam_syslog(pamh, LOG_ERR, "Can't spawn the howdy process: %s (%d)",
               strerror(spawn_res), spawn_res);
    return PAM_AUTHINFO_UNAVAIL;
  }

  // NOTE: We should replace mutex and condition_variable by atomic wait, but
  // it's too recent (C++20)
  std::mutex mutx;
  std::condition_variable convar;
  ConfirmationType confirmation_type(ConfirmationType::Unset);

  std::atomic<bool> cancel_matcher{false};
  optional_task<std::optional<int>> child_task([&] {
    auto status = wait_for_matcher(child_pid, deadline, cancel_matcher);
    {
      std::unique_lock<std::mutex> lock(mutx);
      if (confirmation_type == ConfirmationType::Unset) {
        confirmation_type = ConfirmationType::Howdy;
      }
    }
    convar.notify_one();

    return status;
  });
  child_task.activate();

  // This task waits for the password input (if the workaround wants it)
  optional_task<std::tuple<int, char *>> pass_task(
      [&]() -> std::tuple<int, char *> {
    char *auth_tok_ptr = nullptr;
    int pam_res = pam_get_authtok(
        pamh, PAM_AUTHTOK, const_cast<const char **>(&auth_tok_ptr), nullptr);
    {
      std::unique_lock<std::mutex> lock(mutx);
      if (confirmation_type == ConfirmationType::Unset) {
        confirmation_type = ConfirmationType::Pam;
      }
    }
    convar.notify_one();

    return {pam_res, auth_tok_ptr};
  });

  auto ask_pass = ask_auth_tok && workaround != Workaround::Off;

  // We ask for the password if the function requires it and if a workaround is
  // set
  if (ask_pass) {
    pass_task.activate();
  }

  // Wait for the end either of the child or the password input
  {
    std::unique_lock<std::mutex> lock(mutx);
    convar.wait(lock, [&]() -> bool {
      return confirmation_type != ConfirmationType::Unset;
    });
  }

  // The password has been entered or an error has occurred
  if (confirmation_type == ConfirmationType::Pam) {
    cancel_matcher = true;
    child_task.stop(false);

    // We just wait for the thread to stop since it's this one which sent us the
    // confirmation type
    pass_task.stop(false);

    char *password = nullptr;
    std::tie(pam_res, password) = pass_task.get();

    if (pam_res != PAM_SUCCESS) {
      return pam_res;
    }

    // The password has been entered, we are passing it to PAM stack
    return PAM_IGNORE;
  }

  // The compare process has finished its execution
  child_task.stop(false);

  const auto status = child_task.get();
  if (!status) {
    pam_syslog(pamh, LOG_WARNING,
               "Face matcher deadline exceeded or exit status unavailable");
  }
  const bool matched =
      status && WIFEXITED(*status) && WEXITSTATUS(*status) == EXIT_SUCCESS;

  // A failed or unavailable matcher must not interrupt a password prompt.
  if (!matched && ask_pass) {
    // Wait for the password to be typed
    pass_task.stop(false);

    char *password = nullptr;
    std::tie(pam_res, password) = pass_task.get();

    if (pam_res != PAM_SUCCESS) {
      return pam_res;
    }

    // The password has been entered, we are passing it to PAM stack
    return PAM_IGNORE;
  }
  if (!matched || !ask_pass) {
    return status ? howdy_status(pamh, username, *status, config, conv_function)
                  : PAM_AUTHINFO_UNAVAIL;
  }

  // We want to stop the password prompt, either by canceling the thread when
  // workaround is set to "native", or by emulating "Enter" input with
  // "input"

  // UNSAFE: We cancel the thread using pthread, pam_get_authtok seems to be
  // a cancellation point
  if (workaround == Workaround::Native) {
    pass_task.stop(true);
  } else if (workaround == Workaround::Input) {
    // We check if we have the right permissions on /dev/uinput
    if (euidaccess("/dev/uinput", W_OK | R_OK) != 0) {
      pam_syslog(pamh, LOG_WARNING,
                 "Insufficient permissions to create the fake device");
      conv_function(PAM_ERROR_MSG,
                    S("Insufficient permissions to send Enter "
                      "press, waiting for user to press it instead"));
    } else {
      try {
        EnterDevice enter_device;
        int retries;

        // We try to send it
        enter_device.send_enter_press();

        for (retries = 0;
             retries < MAX_RETRIES &&
             pass_task.wait(DEFAULT_TIMEOUT) == std::future_status::timeout;
             retries++) {
          enter_device.send_enter_press();
        }

        if (retries == MAX_RETRIES) {
          pam_syslog(pamh, LOG_WARNING,
                     "Failed to send enter input before the retries limit");
          conv_function(PAM_ERROR_MSG, S("Failed to send Enter press, waiting "
                                         "for user to press it instead"));
        }
      } catch (std::runtime_error &err) {
        pam_syslog(pamh, LOG_WARNING, "Failed to send enter input: %s",
                   err.what());
        conv_function(PAM_ERROR_MSG, S("Failed to send Enter press, waiting "
                                       "for user to press it instead"));
      }
    }

    // We stop the thread (will block until the enter key is pressed if the
    // input wasn't focused or if the uinput device failed to send keypress)
    pass_task.stop(false);
  }

  return howdy_status(pamh, username, *status, config, conv_function);
}

// Called by PAM when a user needs to be authenticated, for example by running
// the sudo command
PAM_EXTERN auto pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc,
                                    const char **argv) -> int {
  return identify(pamh, flags, argc, argv, true);
}

// Called by PAM when a session is started, such as by the su command
PAM_EXTERN auto pam_sm_open_session(pam_handle_t *pamh, int flags, int argc,
                                    const char **argv) -> int {
  return identify(pamh, flags, argc, argv, false);
}

// The functions below are required by PAM, but not needed in this module
PAM_EXTERN auto pam_sm_acct_mgmt(pam_handle_t *pamh, int flags, int argc,
                                 const char **argv) -> int {
  return PAM_IGNORE;
}
PAM_EXTERN auto pam_sm_close_session(pam_handle_t *pamh, int flags, int argc,
                                     const char **argv) -> int {
  return PAM_IGNORE;
}
PAM_EXTERN auto pam_sm_chauthtok(pam_handle_t *pamh, int flags, int argc,
                                 const char **argv) -> int {
  return PAM_IGNORE;
}
PAM_EXTERN auto pam_sm_setcred(pam_handle_t *pamh, int flags, int argc,
                               const char **argv) -> int {
  return PAM_IGNORE;
}
