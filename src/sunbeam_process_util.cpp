/**
 * @file src/sunbeam_process_util.cpp
 * @brief Shared POSIX subprocess execution and output capture helpers.
 */

// local includes
#include "sunbeam_process_util.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>

#ifdef __linux__
  #include <cerrno>
  #include <csignal>
  #include <fcntl.h>
  #include <poll.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

namespace sunbeam::process_util {
#ifdef __linux__
  namespace {
    void apply_env_overrides_in_child(const std::vector<env_override_t> &env_overrides) {
      for (const auto &[key, value] : env_overrides) {
        if (!key.empty()) {
          setenv(key.c_str(), value.c_str(), 1);
        }
      }
    }

    int wait_for_child(pid_t pid, int timeout_ms, std::chrono::steady_clock::time_point deadline, bool &timed_out) {
      int status = 0;
      if (timeout_ms <= 0) {
        while (waitpid(pid, &status, 0) < 0) {
          if (errno != EINTR) {
            return -1;
          }
        }
      } else {
        while (true) {
          const pid_t r = waitpid(pid, &status, WNOHANG);
          if (r == pid) {
            break;
          }
          if (r < 0) {
            if (errno == EINTR) {
              continue;
            }
            return -1;
          }
          if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return -1;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      }

      if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
      }
      return -1;
    }
  }  // namespace

  exec_result_t run_exec_capture(
    const std::vector<std::string> &args,
    const std::vector<env_override_t> &env_overrides,
    const int timeout_ms
  ) {
    exec_result_t result;
    if (args.empty()) {
      return result;
    }

    int pipefd[2] {-1, -1};
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
      return result;
    }

    const pid_t pid = fork();
    if (pid < 0) {
      close(pipefd[0]);
      close(pipefd[1]);
      return result;
    }

    if (pid == 0) {
      apply_env_overrides_in_child(env_overrides);
      dup2(pipefd[1], STDOUT_FILENO);
      dup2(pipefd[1], STDERR_FILENO);
      close(pipefd[0]);
      close(pipefd[1]);
      std::vector<char *> argv;
      argv.reserve(args.size() + 1);
      for (const auto &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
      }
      argv.push_back(nullptr);
      execvp(argv[0], argv.data());
      _exit(127);
    }

    close(pipefd[1]);

    const auto deadline = timeout_ms > 0
                            ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                            : std::chrono::steady_clock::time_point {};

    std::array<char, 4096> buf {};
    if (timeout_ms <= 0) {
      ssize_t n = 0;
      while ((n = read(pipefd[0], buf.data(), buf.size())) > 0) {
        result.output.append(buf.data(), static_cast<std::size_t>(n));
      }
    } else {
      const int flags = fcntl(pipefd[0], F_GETFL, 0);
      if (flags >= 0) {
        fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
      }
      while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          result.timed_out = true;
          kill(pid, SIGKILL);
          break;
        }
        const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        struct pollfd pfd {};
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        const int pr = poll(&pfd, 1, static_cast<int>(rem_ms > 0 ? rem_ms : 1));
        if (pr < 0) {
          if (errno == EINTR) {
            continue;
          }
          break;
        }
        if (pr == 0) {
          result.timed_out = true;
          kill(pid, SIGKILL);
          break;
        }
        const ssize_t n = read(pipefd[0], buf.data(), buf.size());
        if (n > 0) {
          result.output.append(buf.data(), static_cast<std::size_t>(n));
        } else if (n == 0) {
          break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          break;
        }
      }
    }

    close(pipefd[0]);

    if (result.timed_out) {
      int status = 0;
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      return result;
    }

    result.exit_code = wait_for_child(pid, timeout_ms, deadline, result.timed_out);
    return result;
  }

  bool run_exec_quiet(
    const std::vector<std::string> &args,
    const std::vector<env_override_t> &env_overrides,
    const int timeout_ms
  ) {
    if (args.empty()) {
      return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
      return false;
    }

    if (pid == 0) {
      apply_env_overrides_in_child(env_overrides);
      const int devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > 2) {
          close(devnull);
        }
      }
      std::vector<char *> argv;
      argv.reserve(args.size() + 1);
      for (const auto &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
      }
      argv.push_back(nullptr);
      execvp(argv[0], argv.data());
      _exit(127);
    }

    const auto deadline = timeout_ms > 0
                            ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                            : std::chrono::steady_clock::time_point {};
    bool timed_out = false;
    const int exit_code = wait_for_child(pid, timeout_ms, deadline, timed_out);
    return !timed_out && exit_code == 0;
  }
#else
  exec_result_t run_exec_capture(
    const std::vector<std::string> &args,
    const std::vector<env_override_t> &env_overrides,
    const int timeout_ms
  ) {
    (void) args;
    (void) env_overrides;
    (void) timeout_ms;
    return {};
  }

  bool run_exec_quiet(
    const std::vector<std::string> &args,
    const std::vector<env_override_t> &env_overrides,
    const int timeout_ms
  ) {
    (void) args;
    (void) env_overrides;
    (void) timeout_ms;
    return false;
  }
#endif
}  // namespace sunbeam::process_util
