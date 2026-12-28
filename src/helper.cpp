/* lcos-updates-helper — pkexec-only apt-get update / simulate / upgrade.
 * Copyright (C) 2026 LCOS
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * argv is "simulate", "repair", or "upgrade" plus the reviewed name=version pins.
 * Hard-coded /usr/bin/apt-get. No shell.
 */

#include "apt-parse.hpp"
#include "grub-pc.hpp"
#include "proc-group.hpp"
#include "timeouts.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sstream>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

const char kAptGet[] = "/usr/bin/apt-get";
const char kDpkg[] = "/usr/bin/dpkg";
const char kAptCache[] = "/usr/bin/apt-cache";
const char kDebconfDir[] = "/var/cache/debconf";
const char kSimNoteOpt[] = "-o";
const char kSimNoteVal[] = "APT::Get::Show-User-Simulation-Note=false";
const char kConfdef[] = "Dpkg::Options::=--force-confdef";
const char kConfold[] = "Dpkg::Options::=--force-confold";
const char kQuietVal[] = "quiet=0";
/* Hard Depends still appear as new packages. Recommends would add packages
 * the review never listed. */
const char kNoRecommends[] = "APT::Install-Recommends=false";
/* A script or unpack failure left a package half-installed. dpkg --configure -a
 * is not added here: that command is only for an interrupted dpkg that has
 * already exited (see fail_apt). A full disk is this sentence plus kFreeSpace. */
const char kUpgradeUnfinished[] = "The upgrade stopped with a package left unfinished.";
const char kClickRepair[] = "Click Repair to finish configuring packages.";
const char kFreeSpace[] = "Free disk space, then use Repair to finish configuring packages.";
/* Round 10 (U-1): the window offers a Repair button for this state. */
const char kDpkgRecovery[] =
    "The package installer was interrupted. "
    "Use Repair to finish configuring packages.";
const char kDpkgStillRunning[] =
    "The package installer was interrupted and is still running.";
const char kSafePath[] = "/usr/sbin:/usr/bin:/sbin:/bin";

volatile sig_atomic_t g_stop = 0;
/* Set once the install's apt has started unpacking or configuring. After
 * that, stdin EOF and session SIGTERM/SIGHUP are not a cancel. */
volatile sig_atomic_t g_dpkg_committed = 0;
int g_cancel_fd = -1;

void on_stop_signal(int /*sig*/)
{
  if (g_dpkg_committed)
    return;
  g_stop = 1;
}

const char* apt_get_path()
{
  /* The override is ignored when this process is root, so pkexec cannot be
   * pointed at a caller-supplied apt. Direct non-root runs use it for tests. */
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_APT_GET");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return kAptGet;
}

const char* dpkg_path()
{
  /* Same rule as apt_get_path: root never takes the override. */
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_DPKG");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return kDpkg;
}

struct AptClock {
  int idle_sec = 0;
  int hard_sec = 0;
};

int parse_clock_env(const char* key, int max_sec)
{
  const char* env = std::getenv(key);
  if (env == nullptr || env[0] == '\0')
    return 0;
  char* end = nullptr;
  const long parsed = std::strtol(env, &end, 10);
  if (end == env || *end != '\0' || parsed < 1 || parsed > max_sec)
    return 0;
  return static_cast<int>(parsed);
}

/* Non-root tests may shorten the idle clock (LCOS_UPDATES_TIMEOUT_SEC, 1..30)
 * and the hard cap (LCOS_UPDATES_HARD_CAP_SEC, 1..120). Root ignores both.
 * An idle override without a hard cap uses the same value for both, so the
 * existing kill tests still finish. */
AptClock apt_clock(int idle_fallback, int hard_fallback)
{
  AptClock clock;
  clock.idle_sec = idle_fallback;
  clock.hard_sec = hard_fallback;
  if (geteuid() == 0)
    return clock;
  const int idle = parse_clock_env("LCOS_UPDATES_TIMEOUT_SEC", 30);
  const int hard = parse_clock_env("LCOS_UPDATES_HARD_CAP_SEC", 120);
  if (idle > 0)
    clock.idle_sec = idle;
  if (hard > 0)
    clock.hard_sec = hard;
  else if (idle > 0)
    clock.hard_sec = idle;
  if (clock.hard_sec < clock.idle_sec)
    clock.hard_sec = clock.idle_sec;
  return clock;
}

void write_all_fd(int fd, const std::string& s)
{
  const char* p = s.data();
  size_t left = s.size();
  while (left > 0) {
    const ssize_t n = write(fd, p, left);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    p += n;
    left -= static_cast<size_t>(n);
  }
}

void write_all_stdout(const std::string& s)
{
  write_all_fd(STDOUT_FILENO, s);
}

void announce_ready()
{
  write_all_fd(STDERR_FILENO, "HELPER_READY\n");
}

void emit_phase(const char* phase)
{
  write_all_fd(STDERR_FILENO, std::string("PHASE ") + phase + "\n");
}

void emit(const SimulateResult& result)
{
  write_all_stdout(format_protocol(result));
}

/* Round 13 (U-4): answers the install chose before it failed. emit_error
 * carries them, so a partial failure still reports them. */
std::vector<SimulateResult::DebconfAnswer> g_error_answers;
/* Round 13b: the install child gets DEBCONF_NONINTERACTIVE_SEEN=true so
 * debconf marks every question it would have shown (priority and seen
 * checks applied by debconf itself). DEBCONF_DEBUG is never set: its
 * protocol trace carries answer values, passwords included, and apt copies
 * all dpkg output into /var/log/apt/term.log before the helper sees it. */
bool g_debconf_mark_seen = false;

void emit_error(const std::string& msg)
{
  SimulateResult r;
  r.status = SimulateResult::Error;
  r.error_msg = msg;
  r.debconf_answers = g_error_answers;
  emit(r);
}

bool stop_requested()
{
  /* Once dpkg has started unpacking or configuring, the install finishes.
   * EOF on the cancel pipe and a session SIGTERM/SIGHUP are ignored. */
  if (g_dpkg_committed)
    return false;
  if (g_stop)
    return true;
  if (g_cancel_fd < 0)
    return false;
  pollfd pfd {};
  pfd.fd = g_cancel_fd;
  pfd.events = POLLIN | POLLHUP | POLLERR;
  const int pr = poll(&pfd, 1, 0);
  if (pr < 0)
    return false;
  if (pr == 0)
    return false;
  char buf[256];
  const ssize_t n = read(g_cancel_fd, buf, sizeof buf);
  if (n == 0 || (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)))
    return true;
  return n > 0;
}

std::string saved_env(const char* key)
{
  const char* value = std::getenv(key);
  return value == nullptr ? std::string() : std::string(value);
}

void restore_env(const char* key, const std::string& value)
{
  if (!value.empty())
    setenv(key, value.c_str(), 1);
}

/* watch_configure is false for apt-get update and for simulations. A
 * configuring dpkg latches only for the install invocation, and only while
 * that dpkg is still alive. */
int run_apt(const std::vector<const char*>& args, int idle_sec, int hard_sec, std::string& out,
            std::string& err, bool watch_configure, bool forward_progress = true,
            bool apt_status = true)
{
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int status_pipe[2] = {-1, -1};
  if (pipe(out_pipe) != 0)
    return -1;
  if (pipe(err_pipe) != 0) {
    close(out_pipe[0]);
    close(out_pipe[1]);
    return -1;
  }
  /* Machine-readable dlstatus/pmstatus. Human percent lines stay the fallback
   * when this pipe cannot be created. */
  const bool have_status = pipe(status_pipe) == 0;

  const pid_t pid = fork();
  if (pid < 0) {
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    if (have_status) {
      close(status_pipe[0]);
      close(status_pipe[1]);
    }
    return -1;
  }

  if (pid == 0) {
    /* Own process group so a timeout can signal apt-get and its descendants
     * without signaling this helper. Descendants are signalled by pid. */
    if (setpgid(0, 0) != 0)
      _exit(127);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    /* Session teardown sends SIGHUP. The helper still cancels apt itself
     * with SIGTERM/SIGKILL before dpkg has started. */
    signal(SIGHUP, SIG_IGN);
    std::vector<std::string> saved_args;
    saved_args.reserve(args.size());
    for (const char* arg : args) {
      if (arg == nullptr)
        break;
      saved_args.emplace_back(arg);
    }
    if (saved_args.empty())
      _exit(127);
    if (have_status && apt_status) {
      saved_args.emplace_back("-o");
      saved_args.emplace_back("APT::Status-Fd=3");
    }
    /* Copy the status write end above the standard descriptors before those
     * are replaced. The originals may themselves be 0, 1, or 2. */
    int status_kept = -1;
    if (have_status) {
      status_kept = fcntl(status_pipe[1], F_DUPFD, 8);
      if (status_kept < 0)
        _exit(127);
      close(status_pipe[0]);
      close(status_pipe[1]);
    }
    /* Test seams. Copied before clearenv and restored only when not root. */
    const std::string stub_script = saved_env("LCOS_STUB_SCRIPT");
    const std::string stub_pid = saved_env("LCOS_STUB_PIDFILE");
    const std::string stub_count = saved_env("LCOS_STUB_COUNTFILE");
    const std::string stub_argv = saved_env("LCOS_STUB_ARGVFILE");
    const std::string stub_env = saved_env("LCOS_STUB_ENVFILE");
    const std::string stub_state = saved_env("LCOS_STUB_STATEFILE");
    const int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      close(devnull);
    }
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    if (status_kept >= 0) {
      if (dup2(status_kept, 3) < 0)
        _exit(127);
      if (status_kept != 3)
        close(status_kept);
      fcntl(3, F_SETFD, 0);
    }
    if (clearenv() != 0)
      _exit(127);
    if (setenv("PATH", kSafePath, 1) != 0 || setenv("LANG", "C.UTF-8", 1) != 0 ||
        setenv("LC_ALL", "C.UTF-8", 1) != 0 || setenv("DEBIAN_FRONTEND", "noninteractive", 1) != 0)
      _exit(127);
    if (g_debconf_mark_seen)
      setenv("DEBCONF_NONINTERACTIVE_SEEN", "true", 1);
    if (geteuid() == 0) {
      setenv("HOME", "/root", 1);
    } else {
      restore_env("LCOS_STUB_SCRIPT", stub_script);
      restore_env("LCOS_STUB_PIDFILE", stub_pid);
      restore_env("LCOS_STUB_COUNTFILE", stub_count);
      restore_env("LCOS_STUB_ARGVFILE", stub_argv);
      restore_env("LCOS_STUB_ENVFILE", stub_env);
      restore_env("LCOS_STUB_STATEFILE", stub_state);
    }
    std::vector<char*> argv;
    argv.reserve(saved_args.size() + 1);
    for (std::string& arg : saved_args)
      argv.push_back(arg.data());
    argv.push_back(nullptr);
    execv(saved_args[0].c_str(), argv.data());
    _exit(127);
  }

  setpgid(pid, pid);
  close(out_pipe[1]);
  close(err_pipe[1]);
  fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
  fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
  if (have_status) {
    close(status_pipe[1]);
    status_pipe[1] = -1;
    fcntl(status_pipe[0], F_SETFL, O_NONBLOCK);
  }

  CaptureBuf out_cap;
  CaptureBuf err_cap;
  auto publish = [&]() {
    out = capture_text(out_cap);
    err = capture_text(err_cap);
  };

  bool out_open = true;
  bool err_open = true;
  bool status_open = have_status;
  bool timed_out = false;
  bool cancelled = false;
  bool configuring = false;
  bool interrupted = false;
  char buf[4096];
  struct timespec start {};
  clock_gettime(CLOCK_MONOTONIC, &start);
  struct timespec last_output = start;
  struct timespec last_scan {};
  struct timespec last_progress {};
  bool did_scan = false;
  bool did_progress = false;
  std::string progress_hold;
  std::string status_hold;
  std::string progress_pending;
  std::vector<DpkgNote> dpkg_seen;

  auto elapsed_ms = [](const struct timespec& from) -> long {
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - from.tv_sec) * 1000L + (now.tv_nsec - from.tv_nsec) / 1000000L;
  };
  auto remain_from = [&](const struct timespec& from, int seconds) -> int {
    const long remain = static_cast<long>(seconds) * 1000L - elapsed_ms(from);
    if (remain <= 0)
      return 0;
    if (remain > 1000000000L)
      return 1000000000;
    return static_cast<int>(remain);
  };
  /* Idle restarts when apt writes. The hard cap does not. */
  auto budget_ms = [&]() -> int {
    const int idle = remain_from(last_output, idle_sec);
    const int hard = remain_from(start, hard_sec);
    return idle < hard ? idle : hard;
  };

  auto shift_clock = [](struct timespec& ts, const struct timespec& began, const struct timespec& now) {
    ts.tv_sec += now.tv_sec - began.tv_sec;
    ts.tv_nsec += now.tv_nsec - began.tv_nsec;
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec += ts.tv_nsec / 1000000000L;
      ts.tv_nsec %= 1000000000L;
    } else if (ts.tv_nsec < 0) {
      const long borrow = (-ts.tv_nsec + 999999999L) / 1000000000L;
      ts.tv_sec -= borrow;
      ts.tv_nsec += borrow * 1000000000L;
    }
  };

  struct timespec cfg_began {};
  /* Pause both clocks while a configuring dpkg is alive. The first time that
   * dpkg appears, the install is committed: later EOF or SIGTERM is not a
   * cancel, including the gap before apt starts the next package. */
  auto publish_cfg = [&](bool now_cfg) {
    if (now_cfg == configuring)
      return;
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now_cfg) {
      cfg_began = now;
      g_dpkg_committed = 1;
      g_stop = 0;
      cancelled = false;
    } else {
      shift_clock(start, cfg_began, now);
      shift_clock(last_output, cfg_began, now);
    }
    configuring = now_cfg;
    write_all_fd(STDERR_FILENO, configuring ? "DPKG_STARTED\n" : "DPKG_IDLE\n");
  };

  auto clean_progress = [](const std::string& line) {
    std::string clean;
    for (char ch : line) {
      const unsigned char c = static_cast<unsigned char>(ch);
      if (c < 32)
        continue;
      clean.push_back(ch);
      if (clean.size() >= 240)
        break;
    }
    return clean;
  };
  /* Apt's clear-line is spaces or a bare carriage return. Inst and Conf lines
   * are the simulator's plan, not a status. Neither replaces a real percent. */
  auto drop_progress = [](const std::string& clean) {
    if (is_debconf_trace_line(clean))
      return true;
    if (!progress_line_visible(clean))
      return true;
    return clean.compare(0, 5, "Inst ") == 0 || clean.compare(0, 5, "Conf ") == 0;
  };
  /* By value: flush passes progress_pending, and this clears that string. */
  auto publish_progress = [&](std::string clean) {
    if (!forward_progress || drop_progress(clean))
      return;
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    did_progress = true;
    last_progress = now;
    progress_pending.clear();
    write_all_fd(STDERR_FILENO, "PROGRESS " + clean + "\n");
  };
  auto emit_progress = [&](const std::string& clean) {
    if (!forward_progress || drop_progress(clean))
      return;
    /* A real package name must not be dropped when apt's next line is
     * [Working] a few milliseconds later. */
    if (!progress_package_name(clean).empty()) {
      publish_progress(clean);
      return;
    }
    if (did_progress && elapsed_ms(last_progress) < 200) {
      if (!progress_package_name(progress_pending).empty())
        return;
      progress_pending = clean;
      return;
    }
    publish_progress(clean);
  };
  /* force is the apt-exit path. The 200ms hold must not drop the newest line,
   * including a percent line that never got a newline. */
  auto flush_progress = [&](bool force) {
    if (force && !progress_hold.empty()) {
      const std::string clean = clean_progress(progress_hold);
      progress_hold.clear();
      if (!drop_progress(clean) && progress_package_name(progress_pending).empty())
        progress_pending = clean;
    }
    if (force && !status_hold.empty()) {
      const std::string clean = clean_progress(status_hold);
      status_hold.clear();
      if (!drop_progress(clean) && progress_package_name(progress_pending).empty())
        progress_pending = clean;
    }
    if (progress_pending.empty())
      return;
    if (!force && did_progress && elapsed_ms(last_progress) < 200)
      return;
    publish_progress(progress_pending);
  };
  /* A carriage return ends an apt percent line the same way a newline does.
   * Lines are rate-limited; the newest one is kept until the limit allows it. */
  auto note_apt_output = [&](const char* data, std::size_t n) {
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    last_output = now;
    progress_hold.append(data, n);
    if (progress_hold.size() > 8192)
      progress_hold.erase(0, progress_hold.size() - 1024);
    for (;;) {
      const std::string::size_type cr = progress_hold.find('\r');
      const std::string::size_type nl = progress_hold.find('\n');
      if (cr == std::string::npos && nl == std::string::npos)
        break;
      /* npos is the largest size_t, so "cr < nl" is true when only a
       * carriage return is present. That is the intended cut. */
      /* npos is the largest size_t, so a lone carriage return still wins. */
      const std::string::size_type cut = cr < nl ? cr : nl;
      emit_progress(clean_progress(progress_hold.substr(0, cut)));
      progress_hold.erase(0, cut + 1);
    }
  };
  auto note_status = [&](const char* data, std::size_t n) {
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    last_output = now;
    status_hold.append(data, n);
    if (status_hold.size() > 8192)
      status_hold.erase(0, status_hold.size() - 1024);
    for (;;) {
      const std::string::size_type nl = status_hold.find('\n');
      if (nl == std::string::npos)
        break;
      emit_progress(clean_progress(status_hold.substr(0, nl)));
      status_hold.erase(0, nl + 1);
    }
  };
  auto interrupted_code = [&]() -> int {
    remember_configuring_dpkg(pid, dpkg_seen);
    return configuring_dpkg_alive(dpkg_seen) ? -6 : -5;
  };

  /* /proc is walked at most once a second unless we are about to signal. */
  auto scan_configure = [&](bool force) {
    if (!watch_configure)
      return;
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!force && did_scan) {
      const long ms = (now.tv_sec - last_scan.tv_sec) * 1000L +
                      (now.tv_nsec - last_scan.tv_nsec) / 1000000L;
      if (ms < 1000)
        return;
    }
    did_scan = true;
    last_scan = now;
    const bool now_cfg = process_tree_contains_dpkg(pid);
    if (now_cfg)
      remember_configuring_dpkg(pid, dpkg_seen);
    publish_cfg(now_cfg);
  };

  auto reap_after_kill = [&](int code) -> int {
    flush_progress(true);
    if (out_open)
      close(out_pipe[0]);
    if (err_open)
      close(err_pipe[0]);
    if (status_open)
      close(status_pipe[0]);
    out_open = false;
    err_open = false;
    status_open = false;
    for (;;) {
      int status = 0;
      const pid_t got = waitpid(pid, &status, 0);
      if (got == pid || (got < 0 && errno == ECHILD)) {
        publish();
        return code;
      }
      if (got < 0 && errno == EINTR)
        continue;
      publish();
      return code;
    }
  };

  for (;;) {
    while (out_open || err_open || status_open) {
      scan_configure(false);
      flush_progress(false);
      if (g_dpkg_committed) {
        cancelled = false;
        timed_out = false;
      }
      /* Before dpkg starts, latch cancel but do not act on it while a
       * configuring dpkg is still alive. After it has started, EOF is not
       * a cancel, and neither the idle clock nor the hard cap kills apt. */
      if (stop_requested())
        cancelled = true;
      const bool clocks = !configuring && !g_dpkg_committed;
      if (clocks) {
        if (cancelled)
          break;
        if (budget_ms() <= 0) {
          timed_out = true;
          break;
        }
      }
      pollfd fds[4];
      nfds_t nfd = 0;
      int out_i = -1;
      int err_i = -1;
      int status_i = -1;
      int cancel_i = -1;
      if (out_open) {
        out_i = static_cast<int>(nfd);
        fds[nfd].fd = out_pipe[0];
        fds[nfd].events = POLLIN | POLLHUP | POLLERR;
        fds[nfd].revents = 0;
        nfd++;
      }
      if (err_open) {
        err_i = static_cast<int>(nfd);
        fds[nfd].fd = err_pipe[0];
        fds[nfd].events = POLLIN | POLLHUP | POLLERR;
        fds[nfd].revents = 0;
        nfd++;
      }
      if (status_open) {
        status_i = static_cast<int>(nfd);
        fds[nfd].fd = status_pipe[0];
        fds[nfd].events = POLLIN | POLLHUP | POLLERR;
        fds[nfd].revents = 0;
        nfd++;
      }
      if (!configuring && !g_dpkg_committed && g_cancel_fd >= 0) {
        cancel_i = static_cast<int>(nfd);
        fds[nfd].fd = g_cancel_fd;
        fds[nfd].events = POLLIN | POLLHUP | POLLERR;
        fds[nfd].revents = 0;
        nfd++;
      }
      int slice = 1000;
      if (clocks) {
        const int remain = budget_ms();
        if (remain <= 0) {
          timed_out = true;
          break;
        }
        slice = remain > 200 ? 200 : remain;
      }
      const int pr = poll(fds, nfd, slice);
      if (pr < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (cancel_i >= 0 && (fds[cancel_i].revents & (POLLIN | POLLHUP | POLLERR))) {
        scan_configure(true);
        if (!configuring && stop_requested()) {
          cancelled = true;
          break;
        }
      }
      auto drain = [&](int idx, int fd, bool& open_flag, CaptureBuf& dest) {
        if (idx < 0)
          return;
        if (fds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
          for (;;) {
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n > 0) {
              capture_append(dest, buf, static_cast<std::size_t>(n));
              note_apt_output(buf, static_cast<std::size_t>(n));
              continue;
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
              open_flag = false;
            break;
          }
        }
      };
      drain(out_i, out_pipe[0], out_open, out_cap);
      drain(err_i, err_pipe[0], err_open, err_cap);
      if (status_i >= 0 && (fds[status_i].revents & (POLLIN | POLLHUP | POLLERR))) {
        for (;;) {
          const ssize_t n = read(status_pipe[0], buf, sizeof buf);
          if (n > 0) {
            note_status(buf, static_cast<std::size_t>(n));
            continue;
          }
          if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            status_open = false;
          break;
        }
        if (!status_open)
          close(status_pipe[0]);
      }
    }

    flush_progress(true);
    if (stop_requested())
      cancelled = true;
    if (g_dpkg_committed) {
      cancelled = false;
      timed_out = false;
    }
    if (!(timed_out || cancelled))
      break;
    /* Once this install's dpkg has started, the apt run finishes on its own.
     * Idle and hard budgets do not signal it, including after DPKG_IDLE. */
    if (g_dpkg_committed) {
      timed_out = false;
      cancelled = false;
      if (!out_open && !err_open && !status_open)
        break;
      continue;
    }
    scan_configure(true);
    if (g_dpkg_committed) {
      cancelled = false;
      timed_out = false;
      if (!out_open && !err_open && !status_open)
        break;
      continue;
    }
    if (configuring) {
      /* Do not close apt's pipes and do not return. Wait until apt exits. */
      timed_out = false;
      if (!out_open && !err_open && !status_open)
        break;
      continue;
    }
    bool signaled = false;
    const bool gone = terminate_process_tree(pid, kTermGraceMs, &signaled);
    if (!gone) {
      /* Configuring dpkg is in the tree. Keep the pipes open so apt does not
       * take SIGPIPE, and leave this process alive until apt itself exits. */
      remember_configuring_dpkg(pid, dpkg_seen);
      if (signaled)
        interrupted = true;
      scan_configure(true);
      timed_out = false;
      if (!configuring)
        poll(nullptr, 0, 200);
      if (!out_open && !err_open && !status_open)
        break;
      continue;
    }
    if (interrupted)
      return reap_after_kill(interrupted_code());
    return reap_after_kill(timed_out && !cancelled ? -2 : -3);
  }

  if (out_open)
    close(out_pipe[0]);
  if (err_open)
    close(err_pipe[0]);
  if (status_open)
    close(status_pipe[0]);
  out_open = false;
  err_open = false;
  status_open = false;
  int status = 0;
  for (;;) {
    const pid_t got = waitpid(pid, &status, 0);
    if (got == pid)
      break;
    if (got < 0 && errno == EINTR) {
      if (g_dpkg_committed) {
        cancelled = false;
        continue;
      }
      if (!configuring && stop_requested()) {
        cancelled = true;
        scan_configure(true);
        if (!configuring && !g_dpkg_committed) {
          bool signaled = false;
          const bool gone = terminate_process_tree(pid, kTermGraceMs, &signaled);
          if (!gone) {
            remember_configuring_dpkg(pid, dpkg_seen);
            if (signaled)
              interrupted = true;
            continue;
          }
          publish();
          return interrupted ? interrupted_code() : -3;
        }
      }
      continue;
    }
    if (got < 0 && errno == ECHILD)
      break;
    publish();
    return -1;
  }
  publish();
  flush_progress(true);
  if (g_dpkg_committed) {
    cancelled = false;
    timed_out = false;
  }
  if (interrupted)
    return interrupted_code();
  if (cancelled)
    return -3;
  if (timed_out)
    return -2;
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  return -1;
}

static std::string lower_copy(std::string text)
{
  for (char& ch : text)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return text;
}

static bool is_generic_dpkg_line(const std::string& line)
{
  const std::string lower = lower_copy(line);
  return lower.find("sub-process") != std::string::npos && lower.find("dpkg") != std::string::npos &&
         lower.find("returned an error code") != std::string::npos;
}

static bool apt_says_dpkg_interrupted(const std::string& text)
{
  const std::string lower = lower_copy(text);
  return lower.find("dpkg was interrupted") != std::string::npos ||
         lower.find("received a signal") != std::string::npos ||
         lower.find("terminated by signal") != std::string::npos ||
         lower.find("exited unexpectedly") != std::string::npos;
}

static std::string trim_ws(std::string line)
{
  while (!line.empty() &&
         (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
    line.pop_back();
  std::size_t i = 0;
  while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
    ++i;
  return line.substr(i);
}

std::string first_error_line(const std::string& out, const std::string& err)
{
  const std::string text = err.empty() ? out : err + "\n" + out;
  std::string normalized;
  normalized.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      normalized.push_back('\n');
      if (i + 1 < text.size() && text[i + 1] == '\n')
        ++i;
      continue;
    }
    normalized.push_back(text[i]);
  }
  std::istringstream in(normalized);
  std::string line;
  std::string dpkg_error;
  std::string dpkg_detail;
  std::string processed;
  std::string space;
  std::string cause;
  std::string first_e;
  std::string first_err;
  std::string last;
  bool in_processed = false;
  bool no_space = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty())
      continue;
    last = line;
    const std::string lower = lower_copy(line);
    const bool space_line = lower.find("no space left on device") != std::string::npos ||
                            lower.find("read-only file system") != std::string::npos;
    if (space_line)
      no_space = true;
    const bool processing_header = lower.find("dpkg: error") != std::string::npos &&
                                   lower.find("error processing") != std::string::npos;
    if (lower.find("errors were encountered while processing") == 0) {
      in_processed = true;
      continue;
    }
    if (in_processed) {
      /* dpkg lists one name per line, indented. Round 11 (U-3): any other
       * line ends the list, so "Setting up beta (2.0) ..." from stdout is
       * not joined in as a package name. */
      const std::string name_only = trim_ws(line);
      const bool name_line = (line[0] == ' ' || line[0] == '\t') && !name_only.empty() &&
                             name_only.find(' ') == std::string::npos;
      if (!name_line) {
        in_processed = false;
      } else {
        const std::string name = trim_ws(line);
        if (!name.empty()) {
          if (!processed.empty())
            processed += ", ";
          processed += name;
        }
        continue;
      }
    }
    if (processing_header && dpkg_error.empty() && !is_generic_dpkg_line(line)) {
      dpkg_error = trim_ws(line);
      dpkg_detail.clear();
      continue;
    }
    if (!dpkg_error.empty() && dpkg_detail.empty() && !is_generic_dpkg_line(line) &&
        line.compare(0, 2, "E:") != 0 && !processing_header) {
      dpkg_detail = trim_ws(line);
      continue;
    }
    const bool dpkg_cause = lower.find("dpkg: error") != std::string::npos ||
                            lower.find("error processing") != std::string::npos ||
                            lower.find("dpkg was interrupted") != std::string::npos;
    if (space.empty() && space_line)
      space = trim_ws(line);
    if (cause.empty() && (space_line || dpkg_cause) && !is_generic_dpkg_line(line))
      cause = trim_ws(line);
    if (first_e.empty() && line.compare(0, 2, "E:") == 0)
      first_e = trim_ws(line);
    if (first_err.empty() && line.compare(0, 4, "Err:") == 0)
      first_err = trim_ws(line);
  }
  /* Unpack or configure failed. Keep the header and the detail line under it
   * (a postinst exit status, or "No space left on device"). A lock message
   * never reaches this path. dpkg --configure -a is not added: that hint is
   * only for an interrupted dpkg that has exited. */
  /* Round 2 QA (L2-1): apt's --no-remove refusal ("E: Packages need to be
   * removed but remove is disabled.") is jargon, and the first E: line drops
   * the "will be REMOVED" list above it. Say it plainly, with the names. */
  if (apt_says_remove_disabled(text))
    return no_remove_message(text);
  if (!dpkg_error.empty()) {
    std::string msg = dpkg_error;
    if (!dpkg_detail.empty() && msg.find(dpkg_detail) == std::string::npos)
      msg += "\n" + dpkg_detail;
    if (!processed.empty())
      msg += "\nErrors were encountered while processing: " + processed;
    if (!apt_says_dpkg_interrupted(text)) {
      msg += "\n";
      msg += kUpgradeUnfinished;
      msg += "\n";
      msg += kClickRepair;
      if (no_space) {
        msg += "\n";
        msg += kFreeSpace;
      }
    }
    return msg;
  }
  /* Apt prints the generic subprocess E: after dpkg has already said why.
   * Keep the package line and the "no space left" continuation together. */
  if (!dpkg_error.empty() && !space.empty() && dpkg_error.find(space) == std::string::npos)
    cause = dpkg_error + "\n" + space;
  if (!cause.empty() && (first_e.empty() || is_generic_dpkg_line(first_e)))
    return cause;
  if (!first_e.empty() && !is_generic_dpkg_line(first_e))
    return first_e;
  if (!cause.empty())
    return cause;
  if (!first_e.empty())
    return first_e;
  std::string chosen;
  if (!first_err.empty())
    chosen = first_err;
  else if (!last.empty())
    chosen = trim_ws(last);
  else
    chosen = "apt-get failed";
  return chosen;
}

/* Returns false when the caller should already have emitted an error and
 * should return 1. A partial index failure sets warning and returns true
 * so the caller still simulates or upgrades. Update never latches dpkg. */
bool refresh_package_lists(const char* cancel_msg, const char* timeout_msg, std::string& warning)
{
  const std::string apt = apt_get_path();
  const std::vector<const char*> update_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, kSimNoteOpt,
                                               kQuietVal, "update"};
  std::string out;
  std::string err;
  const AptClock clock = apt_clock(kUpdateIdleSec, kUpdateHardCapSec);
  const int rc = run_apt(update_argv, clock.idle_sec, clock.hard_sec, out, err, false);
  if (rc == -5) {
    emit_error(kDpkgRecovery);
    return false;
  }
  if (rc == -6) {
    emit_error(kDpkgStillRunning);
    return false;
  }
  if (rc == -3) {
    emit_error(cancel_msg);
    return false;
  }
  if (rc == -2) {
    emit_error(timeout_msg);
    return false;
  }
  const std::string blob = err + "\n" + out;
  const UpdateFetch fetch = classify_apt_update(blob);
  if (fetch.kind == UpdateFetchKind::Total) {
    emit_error(fetch.detail.empty() ? first_error_line(out, err) : fetch.detail);
    return false;
  }
  if (rc != 0) {
    if (fetch.kind == UpdateFetchKind::Partial) {
      warning = fetch.detail.empty() ? apt_index_warning(blob) : fetch.detail;
      if (warning.empty())
        warning = first_error_line(out, err);
      return true;
    }
    emit_error(first_error_line(out, err));
    return false;
  }
  if (fetch.kind == UpdateFetchKind::Partial)
    warning = fetch.detail.empty() ? apt_index_warning(blob) : fetch.detail;
  return true;
}

bool valid_pin(const std::string& pin)
{
  const std::string::size_type eq = pin.find('=');
  if (eq == std::string::npos || eq == 0 || eq + 1 >= pin.size())
    return false;
  if (pin.find('=', eq + 1) != std::string::npos)
    return false;
  const std::string name = pin.substr(0, eq);
  const std::string ver = pin.substr(eq + 1);
  if (name.empty() || ver.empty() || name.size() > 200 || ver.size() > 200)
    return false;
  auto name_char = [](unsigned char c) {
    return std::islower(c) || std::isdigit(c);
  };
  auto arch_char = [](unsigned char c) {
    return std::islower(c) || std::isdigit(c);
  };
  std::string base = name;
  const std::string::size_type colon = name.find(':');
  if (colon != std::string::npos) {
    if (name.find(':', colon + 1) != std::string::npos)
      return false;
    base = name.substr(0, colon);
    const std::string arch = name.substr(colon + 1);
    if (arch.size() < 2 || arch.size() > 20)
      return false;
    if (!std::islower(static_cast<unsigned char>(arch[0])))
      return false;
    for (char ch : arch) {
      if (!arch_char(static_cast<unsigned char>(ch)))
        return false;
    }
  }
  if (base.empty() || !name_char(static_cast<unsigned char>(base[0])))
    return false;
  for (char ch : base) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (name_char(c) || c == '+' || c == '-' || c == '.')
      continue;
    return false;
  }
  if (!std::isdigit(static_cast<unsigned char>(ver[0])))
    return false;
  int colons = 0;
  for (char ch : ver) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == ':')
      ++colons;
    if (std::isalnum(c) || c == '.' || c == '+' || c == '~' || c == '-' || c == ':')
      continue;
    return false;
  }
  return colons <= 1;
}

bool same_package_set(const std::vector<PackageUpgrade>& packages, const std::vector<std::string>& pins)
{
  if (packages.size() != pins.size())
    return false;
  std::vector<std::string> got;
  got.reserve(packages.size());
  for (const auto& pkg : packages)
    got.push_back(pkg.name + "=" + canonical_deb_version(pkg.new_version));
  std::vector<std::string> want;
  want.reserve(pins.size());
  for (const auto& pin : pins) {
    const std::string::size_type eq = pin.find('=');
    if (eq == std::string::npos) {
      want.push_back(pin);
      continue;
    }
    want.push_back(pin.substr(0, eq) + "=" + canonical_deb_version(pin.substr(eq + 1)));
  }
  std::sort(got.begin(), got.end());
  std::sort(want.begin(), want.end());
  return got == want;
}

int fail_apt(int rc, const std::string& out, const std::string& err, const char* cancel_msg,
             const char* timeout_msg, const std::string& update_warning)
{
  if (rc == -5) {
    emit_error(kDpkgRecovery);
    return 1;
  }
  if (rc == -6) {
    emit_error(kDpkgStillRunning);
    return 1;
  }
  if (rc == -3) {
    emit_error(cancel_msg);
    return 1;
  }
  if (rc == -2) {
    emit_error(timeout_msg);
    return 1;
  }
  if (rc != 0) {
    std::string msg = first_error_line(out, err);
    /* Round 11 (U-2): a held lock leads with the plain sentence. */
    if (error_says_locked(err + "\n" + out))
      msg = std::string(kAnotherInstaller) + "\n" + msg;
    /* configure -a only after an interrupted dpkg has actually exited.
     * A full disk or a lock is the apt line by itself. */
    if (apt_says_dpkg_interrupted(err + "\n" + out))
      msg += "\n" + std::string(kDpkgRecovery);
    if (!update_warning.empty())
      msg = update_warning + "\n" + msg;
    emit_error(msg);
    return 1;
  }
  return 0;
}

std::string read_limited(const char* path, std::size_t cap)
{
  FILE* file = std::fopen(path, "r");
  if (file == nullptr)
    return {};
  std::string out;
  char buf[4096];
  while (out.size() < cap) {
    const std::size_t n = std::fread(buf, 1, sizeof buf, file);
    if (n == 0)
      break;
    const std::size_t room = cap - out.size();
    out.append(buf, n > room ? room : n);
  }
  std::fclose(file);
  return out;
}

const char* dpkg_status_path()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_DPKG_STATUS");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return "/var/lib/dpkg/status";
}

void note_holds(SimulateResult& result)
{
  apply_held_packages(result, read_limited(dpkg_status_path(), 8 * 1024 * 1024));
}

const char* dpkg_updates_dir()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_DPKG_UPDATES_DIR");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return "/var/lib/dpkg/updates";
}

/* dpkg writes numbered journal files here while it changes the status
 * database and folds them back in when it finishes. Any left over mean
 * dpkg itself was killed. */
bool dpkg_journal_pending()
{
  DIR* dir = opendir(dpkg_updates_dir());
  if (dir == nullptr)
    return false;
  bool pending = false;
  while (struct dirent* ent = readdir(dir)) {
    const char* n = ent->d_name;
    if (n[0] == '\0' || n[0] == '.')
      continue;
    bool digits = true;
    for (const char* c = n; *c != '\0'; ++c)
      digits = digits && std::isdigit(static_cast<unsigned char>(*c));
    if (digits) {
      pending = true;
      break;
    }
  }
  closedir(dir);
  return pending;
}

std::vector<std::string> current_unfinished()
{
  return unfinished_packages(read_limited(dpkg_status_path(), 64 * 1024 * 1024));
}

/* Round 11 (U-1): apt-get -s upgrade succeeds with half-configured or
 * unpacked packages ("N not fully installed or removed") and an interrupted
 * dpkg journal. Check and Install stop here and point at Repair instead of
 * reporting "kept back" over a broken system. */
bool report_unfinished()
{
  const std::vector<std::string> names = current_unfinished();
  const bool journal = dpkg_journal_pending();
  if (names.empty() && !journal)
    return false;
  emit_error(unfinished_message(names, journal));
  return true;
}

const char* reboot_file_path()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_REBOOT_FILE");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return "/var/run/reboot-required";
}

struct RebootSnap {
  bool present = false;
  long long mtime_sec = 0;
  long long mtime_nsec = 0;
  std::vector<std::string> pkgs;
};

std::vector<std::string> read_reboot_pkgs(const char* path)
{
  std::vector<std::string> pkgs;
  const std::string text = read_limited((std::string(path) + ".pkgs").c_str(), 64 * 1024);
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty())
      pkgs.push_back(line);
  }
  return pkgs;
}

RebootSnap snapshot_reboot()
{
  RebootSnap snap;
  const char* path = reboot_file_path();
  struct stat st {};
  if (stat(path, &st) != 0)
    return snap;
  snap.present = true;
  snap.mtime_sec = static_cast<long long>(st.st_mtim.tv_sec);
  snap.mtime_nsec = static_cast<long long>(st.st_mtim.tv_nsec);
  snap.pkgs = read_reboot_pkgs(path);
  return snap;
}

void note_reboot_delta(SimulateResult& result, const RebootSnap& before)
{
  const RebootSnap after = snapshot_reboot();
  if (!after.present)
    return;
  std::vector<std::string> added;
  for (const auto& name : after.pkgs) {
    bool seen = false;
    for (const auto& old : before.pkgs) {
      if (old == name)
        seen = true;
    }
    if (!seen)
      added.push_back(name);
  }
  /* Presence, mtime, and .pkgs were snapshotted. Growth is a new package
   * name. A file that was already there, even if apt touched it, is not
   * this install's restart. */
  const bool appeared = !before.present;
  const bool grew = before.present && !added.empty();
  (void)after.mtime_sec;
  (void)after.mtime_nsec;
  (void)before.mtime_sec;
  (void)before.mtime_nsec;
  if (appeared) {
    result.reboot_required = true;
    result.reboot_pkgs = after.pkgs;
    return;
  }
  if (grew) {
    result.reboot_required = true;
    result.reboot_pkgs = added;
    result.reboot_already = true;
    result.reboot_pending_pkgs = before.pkgs;
    return;
  }
  result.reboot_already = true;
  result.reboot_pending_pkgs = after.pkgs;
}

void note_transaction_reboot(SimulateResult& result, const std::vector<std::string>& pins)
{
  const std::vector<std::string> found = reboot_trigger_packages(pins);
  if (found.empty())
    return;
  if (!result.reboot_required)
    result.reboot_pkgs.clear();
  result.reboot_required = true;
  for (const auto& name : found) {
    if (std::find(result.reboot_pkgs.begin(), result.reboot_pkgs.end(), name) == result.reboot_pkgs.end())
      result.reboot_pkgs.push_back(name);
  }
  /* Already-pending names stay in reboot_pending_pkgs only. */
  std::vector<std::string> pending;
  for (const auto& name : result.reboot_pending_pkgs) {
    if (std::find(result.reboot_pkgs.begin(), result.reboot_pkgs.end(), name) == result.reboot_pkgs.end())
      pending.push_back(name);
  }
  result.reboot_pending_pkgs = pending;
  result.reboot_already = !pending.empty();
}

void append_unique(std::vector<std::string>& dst, const std::vector<std::string>& src)
{
  for (const auto& name : src) {
    bool seen = false;
    for (const auto& have : dst) {
      if (have == name)
        seen = true;
    }
    if (!seen)
      dst.push_back(name);
  }
}

void carry_simulation(SimulateResult& result, const SimulateResult& sim)
{
  append_unique(result.phased, sim.phased);
  append_unique(result.held, sim.held);
  append_unique(result.kept_back, sim.kept_back);
  append_unique(result.unclassified, sim.unclassified);
  for (const auto& removal : sim.kept_removals) {
    bool seen = false;
    for (const auto& have : result.kept_removals) {
      if (have.package == removal.package)
        seen = true;
    }
    if (!seen)
      result.kept_removals.push_back(removal);
  }
  std::vector<std::string> still;
  for (const auto& name : result.kept_back) {
    bool drop = false;
    for (const auto& held : result.held) {
      if (held == name)
        drop = true;
    }
    for (const auto& phased : result.phased) {
      if (phased == name)
        drop = true;
    }
    for (const auto& removal : result.kept_removals) {
      if (removal.package == name)
        drop = true;
    }
    for (const auto& unseen : result.unclassified) {
      if (unseen == name)
        drop = true;
    }
    if (!drop)
      still.push_back(name);
  }
  result.kept_back.swap(still);
}

int kept_budget_sec()
{
  if (geteuid() == 0)
    return kKeptClassifySec;
  const char* env = std::getenv("LCOS_UPDATES_KEPT_BUDGET_SEC");
  if (env == nullptr || env[0] == '\0')
    return kKeptClassifySec;
  char* end = nullptr;
  const long parsed = std::strtol(env, &end, 10);
  if (end == env || *end != '\0' || parsed < 0 || parsed > kKeptClassifySec)
    return kKeptClassifySec;
  return static_cast<int>(parsed);
}

bool name_in(const std::string& name, const std::vector<std::string>* names)
{
  if (names == nullptr)
    return false;
  for (const auto& have : *names) {
    if (have == name)
      return true;
  }
  return false;
}

void emit_kept_status(std::size_t index, std::size_t total)
{
  std::ostringstream msg;
  if (index == 0)
    msg << "PROGRESS Checking kept-back packages…\n";
  else
    msg << "PROGRESS Checking kept-back packages… (" << index << " of " << total << ")\n";
  write_all_fd(STDERR_FILENO, msg.str());
}

bool package_named(const std::vector<PackageUpgrade>& packages, const std::string& name)
{
  for (const auto& pkg : packages) {
    if (pkg.name == name)
      return true;
  }
  return false;
}

bool same_new_version(const PackageUpgrade& have, const PackageUpgrade& want)
{
  return canonical_deb_version(have.new_version) == canonical_deb_version(want.new_version);
}

void finish_adopted(SimulateResult& result)
{
  if (result.adopted_kept.empty() && result.new_packages.empty() && result.kept_upgrades.empty())
    return;
  if (!result.packages.empty() && result.status != SimulateResult::Error)
    result.status = SimulateResult::Upgrades;
  if (result.kept_back.empty())
    result.not_upgraded_count = 0;
  else if (!result.adopted_kept.empty())
    result.not_upgraded_count = static_cast<int>(result.kept_back.size());
}

/* A kept-back probe is safe to install when it upgrades that package, adds
 * only new packages or further upgrades, and removes or downgrades nothing.
 * The probed package must appear as an Inst upgrade. An empty or failed
 * probe stays kept back. */
bool adopt_kept_plan(SimulateResult& result, const std::string& name, const InstallPlan& plan)
{
  const PackageUpgrade* self = nullptr;
  for (const auto& pkg : plan.inst) {
    if (pkg.name == name)
      self = &pkg;
  }
  if (self == nullptr || self->old_version.empty() || self->old_version == "-")
    return false;
  if (!valid_pin(self->name + "=" + self->new_version))
    return false;
  for (const auto& have : result.packages) {
    if (have.name == self->name && !same_new_version(have, *self))
      return false;
  }

  std::vector<PackageUpgrade> ups;
  std::vector<PackageUpgrade> news;
  for (const auto& pkg : plan.inst) {
    if (pkg.name == name)
      continue;
    if (!valid_pin(pkg.name + "=" + pkg.new_version))
      return false;
    if (pkg.old_version.empty() || pkg.old_version == "-") {
      if (package_named(result.packages, pkg.name) || package_named(ups, pkg.name))
        return false;
      for (const auto& have : result.new_packages) {
        if (have.name == pkg.name && !same_new_version(have, pkg))
          return false;
      }
      for (const auto& have : news) {
        if (have.name == pkg.name && !same_new_version(have, pkg))
          return false;
      }
      news.push_back(pkg);
    } else {
      for (const auto& have : result.packages) {
        if (have.name == pkg.name && !same_new_version(have, pkg))
          return false;
      }
      for (const auto& have : result.new_packages) {
        if (have.name == pkg.name)
          return false;
      }
      for (const auto& have : news) {
        if (have.name == pkg.name)
          return false;
      }
      ups.push_back(pkg);
    }
  }
  for (const auto& fresh : plan.newly) {
    bool found = false;
    for (const auto& pkg : news) {
      if (pkg.name == fresh)
        found = true;
    }
    if (!found)
      return false;
  }

  if (!package_named(result.packages, self->name)) {
    result.packages.push_back(*self);
    result.kept_upgrades.push_back(*self);
  }
  for (const auto& pkg : ups) {
    if (!package_named(result.packages, pkg.name)) {
      result.packages.push_back(pkg);
      result.kept_upgrades.push_back(pkg);
    }
  }
  for (const auto& pkg : news) {
    if (!package_named(result.new_packages, pkg.name))
      result.new_packages.push_back(pkg);
  }
  bool seen = false;
  for (const auto& have : result.adopted_kept) {
    if (have == name)
      seen = true;
  }
  if (!seen)
    result.adopted_kept.push_back(name);
  return true;
}

/* apt-get -s upgrade does not say whether a kept-back package needs a new
 * dependency or would remove one. A read-only install simulation of that
 * one package does. The pass has a short clock. A name that is not probed,
 * or whose probe does not exit 0 and prints no REMOVED list, stays
 * unclassified. It is not described as needing extra packages.
 * skip lists names an earlier pass already classified, so install does not
 * probe them again. honor_cancel is false after the packages are installed:
 * a closed pipe must not hide that result. adopt is true for the check and
 * the pre-install pass: a probe that only adds packages joins the install
 * set. After the install has finished, adopt is false so a later probe
 * cannot hide a package that is still kept back. Returns false when the
 * check or the pre-install pass was cancelled. */
bool classify_kept_removals(SimulateResult& result, const std::vector<std::string>* skip,
                            bool honor_cancel, bool adopt)
{
  if (result.kept_back.empty())
    return true;
  const std::size_t total = result.kept_back.size();
  emit_kept_status(0, total);
  struct timespec began {};
  clock_gettime(CLOCK_MONOTONIC, &began);
  const int budget = kept_budget_sec();
  auto elapsed_sec = [&]() -> long {
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec - began.tv_sec;
  };

  std::vector<std::string> pending = result.kept_back;
  std::vector<std::string> extra;
  result.kept_back.clear();
  const std::string apt = apt_get_path();
  bool over = false;
  for (std::size_t i = 0; i < pending.size(); ++i) {
    const std::string& name = pending[i];
    if (name_in(name, skip)) {
      extra.push_back(name);
      continue;
    }
    if (stop_requested()) {
      if (honor_cancel)
        return false;
      over = true;
    }
    if (over || elapsed_sec() >= budget) {
      over = true;
      result.unclassified.push_back(name);
      continue;
    }
    if (!valid_pin(name + "=1")) {
      result.unclassified.push_back(name);
      continue;
    }
    emit_kept_status(i + 1, total);
    const std::vector<const char*> argv = {apt.c_str(), "-s",        "-o", kNoRecommends, "-q",
                                           "install",   "--only-upgrade", name.c_str()};
    std::string out;
    std::string err;
    int remain = budget - static_cast<int>(elapsed_sec());
    if (remain < 1)
      remain = 1;
    int idle = kKeptProbeIdleSec;
    int hard = kKeptProbeHardSec;
    if (hard > remain)
      hard = remain;
    if (idle > hard)
      idle = hard;
    AptClock clock = apt_clock(idle, hard);
    if (clock.hard_sec > remain) {
      clock.hard_sec = remain;
      if (clock.idle_sec > clock.hard_sec)
        clock.idle_sec = clock.hard_sec;
    }
    const sig_atomic_t saved_commit = g_dpkg_committed;
    g_dpkg_committed = 0;
    const int rc = run_apt(argv, clock.idle_sec, clock.hard_sec, out, err, false, false);
    g_dpkg_committed = saved_commit;
    if (honor_cancel && (rc == -3 || stop_requested()))
      return false;
    const InstallPlan plan = parse_install_plan(out + "\n" + err);
    if (!plan.removed.empty() || plan.remove_count > 0) {
      SimulateResult::KeptRemoval removal;
      removal.package = name;
      removal.removes = plan.removed;
      result.kept_removals.push_back(removal);
      continue;
    }
    if (rc != 0) {
      result.unclassified.push_back(name);
      continue;
    }
    const bool downgrade = !plan.downgraded.empty() || plan.downgrade_count > 0;
    if (adopt && !downgrade && result.status != SimulateResult::Error &&
        adopt_kept_plan(result, name, plan))
      continue;
    extra.push_back(name);
  }
  result.kept_back.swap(extra);
  if (adopt)
    finish_adopted(result);
  return true;
}

/* apt-get -s upgrade does not print a size. --print-uris upgrade does, and
 * it returns before apt downloads or unpacks. Returns false on cancel. */
/* Round 12 (U-1). Root always uses the system paths. Non-root runs use
 * them only through the test overrides; without one, detection is skipped. */
const char* apt_cache_path()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_APT_CACHE");
    return env != nullptr && env[0] == '/' ? env : nullptr;
  }
  return kAptCache;
}

std::string debconf_dir()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_DEBCONF_DIR");
    return env != nullptr && env[0] == '/' ? std::string(env) : std::string();
  }
  return kDebconfDir;
}

std::string read_debconf(const char* file)
{
  const std::string dir = debconf_dir();
  if (dir.empty())
    return {};
  return read_limited((dir + "/" + file).c_str(), 32 * 1024 * 1024);
}

const char* dpkg_deb_path()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_DPKG_DEB");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return "/usr/bin/dpkg-deb";
}

void remove_probe_dir(const std::string& dir)
{
  /* Only this helper's own mkdtemp directory: files and one partial/ level. */
  for (const std::string& sub : {dir + "/partial", dir}) {
    if (DIR* d = opendir(sub.c_str())) {
      while (struct dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n == "." || n == "..")
          continue;
        unlink((sub + "/" + n).c_str());
      }
      closedir(d);
    }
  }
  rmdir((dir + "/partial").c_str());
  rmdir(dir.c_str());
}

std::string probe_base()
{
  if (geteuid() != 0) {
    const char* state = std::getenv("LCOS_UPDATES_STATE_DIR");
    return state != nullptr && state[0] == '/' ? std::string(state) : std::string();
  }
  return "/var/cache/apt";
}

/* Round 14 (U-1): versions up to 0.9.4-6 downloaded into a private
 * lcos-updates-templates.XXXXXX directory that a killed helper left behind.
 * The helper no longer makes one; remove any that are left. Only real
 * directories (not symlinks) owned by this user, in the root-owned cache. */
void remove_stale_probe_dirs()
{
  const std::string base = probe_base();
  if (base.empty())
    return;
  DIR* d = opendir(base.c_str());
  if (d == nullptr)
    return;
  std::vector<std::string> stale;
  const std::string prefix = "lcos-updates-templates.";
  while (struct dirent* e = readdir(d)) {
    const std::string n = e->d_name;
    if (n.compare(0, prefix.size(), prefix) != 0 || n.size() != prefix.size() + 6 ||
        n.find('/') != std::string::npos)
      continue;
    struct stat st {};
    if (fstatat(dirfd(d), n.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid())
      continue;
    stale.push_back(base + "/" + n);
  }
  closedir(d);
  for (const auto& dir : stale)
    remove_probe_dir(dir);
}

/* apt's archive name for NAME=VERSION: NAME_VERSION_ with ':' as %3a. */
std::string archive_prefix(const std::string& pin)
{
  const std::size_t eq = pin.find('=');
  std::string ver = pin.substr(eq + 1);
  std::string quoted;
  for (char c : ver)
    quoted += c == ':' ? std::string("%3a") : std::string(1, c);
  return pin.substr(0, eq) + "_" + quoted + "_";
}

/* Round 14 (U-2, U-3): downloads the pinned packages with apt into apt's own
 * archive cache, where Install reuses them and a repeated Check downloads
 * nothing again. apt verifies each file's checksum before it lands there.
 * A deb is inspected only when the download (and, for file: sources, the
 * --print-uris pass) succeeded; a failed or mismatched download is never
 * opened. Adds each package whose control area has a templates member.
 * False only on cancel. */
bool debs_with_templates(const std::vector<std::string>& pins, std::vector<std::string>& found)
{
  std::string archives_dir = "/var/cache/apt/archives";
  if (geteuid() != 0) {
    const std::string base = probe_base();
    if (base.empty())
      return true;
    archives_dir = base + "/archives";
    mkdir(archives_dir.c_str(), 0755);
    mkdir((archives_dir + "/partial").c_str(), 0700);
  }
  const std::string archives = "Dir::Cache::archives=" + archives_dir + "/";
  std::vector<const char*> argv = {apt_get_path(), "-q", "-y", "-o", archives.c_str(), "--download-only",
                                   "--no-install-recommends", "install"};
  for (const auto& pin : pins)
    argv.push_back(pin.c_str());
  std::string out;
  std::string err;
  const sig_atomic_t saved_commit = g_dpkg_committed;
  g_dpkg_committed = 0;
  int rc = run_apt(argv, kDownloadSizeIdleSec, kDownloadSizeHardSec, out, err, false, false, false);
  const bool downloaded = rc == 0;
  bool uris_ok = false;
  if (downloaded && !stop_requested()) {
    /* The same request with --print-uris names file: sources, which apt
     * reads in place instead of copying. */
    std::vector<const char*> uargv = argv;
    uargv.insert(uargv.begin() + 1, "--print-uris");
    out.clear();
    err.clear();
    rc = run_apt(uargv, kDownloadSizeIdleSec, kDownloadSizeHardSec, out, err, false, false, false);
    uris_ok = rc == 0;
  }
  g_dpkg_committed = saved_commit;
  if (rc == -3 || stop_requested())
    return false;
  /* U-3: a failed download (hash mismatch included) inspects nothing. */
  if (!downloaded)
    return true;
  for (const auto& pin : pins) {
    const std::string name = pin.substr(0, pin.find('='));
    const std::string want_prefix = archive_prefix(pin);
    std::string deb;
    if (DIR* d = opendir(archives_dir.c_str())) {
      while (struct dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.compare(0, want_prefix.size(), want_prefix) == 0 && n.size() > 4 &&
            n.compare(n.size() - 4, 4, ".deb") == 0 && n.find('/') == std::string::npos) {
          struct stat st {};
          if (fstatat(dirfd(d), n.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
            deb = archives_dir + "/" + n;
        }
      }
      closedir(d);
    }
    /* A file: source is used in place; apt does not copy it. */
    if (deb.empty() && uris_ok) {
      std::istringstream lines(out);
      std::string line;
      const std::string want = "'file:";
      while (std::getline(lines, line)) {
        if (line.compare(0, want.size(), want) != 0)
          continue;
        const std::size_t end = line.find('\'', 1);
        if (end == std::string::npos)
          continue;
        const std::string path = line.substr(want.size(), end - want.size());
        const std::size_t slash = path.rfind('/');
        const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
        if (base.compare(0, want_prefix.size(), want_prefix) == 0 && path.find('%') == std::string::npos &&
            path.find("/../") == std::string::npos)
          deb = path;
      }
    }
    if (deb.empty())
      continue;
    std::string info;
    std::string info_err;
    const std::vector<const char*> iargv = {dpkg_deb_path(), "--info", deb.c_str(), "templates"};
    const int irc = run_apt(iargv, kDownloadSizeIdleSec, kDownloadSizeHardSec, info, info_err, false, false, false);
    if (irc == -3 || stop_requested())
      return false;
    if (irc == 0 && info.find("Template:") != std::string::npos)
      found.push_back(name);
  }
  return true;
}

/* Packages in the reviewed set that may ask debconf questions: the candidate
 * depends on debconf (dh_installdebconf adds that when a package ships
 * templates), or the installed version already owns questions. The install
 * stays non-interactive; this only lets the window say so beforehand. */
bool note_debconf(SimulateResult& result, bool inspect_debs)
{
  result.debconf_pkgs.clear();
  std::vector<std::string> names;
  std::vector<std::string> pins;
  for (const auto* list : {&result.packages, &result.new_packages})
    for (const auto& pkg : *list)
      if (valid_pin(pkg.name + "=" + pkg.new_version)) {
        names.push_back(pkg.name);
        pins.push_back(pkg.name + "=" + pkg.new_version);
      }
  if (names.empty())
    return true;
  std::vector<std::string> found;
  if (const char* cache = apt_cache_path()) {
    std::vector<const char*> argv = {cache, "show", "--no-all-versions"};
    for (const auto& pin : pins)
      argv.push_back(pin.c_str());
    std::string out;
    std::string err;
    const int rc = run_apt(argv, kDownloadSizeIdleSec, kDownloadSizeHardSec, out, err, false, false, false);
    if (rc == -3 || stop_requested())
      return false;
    found = packages_depending_on_debconf(out);
  }
  for (const auto& owner : debconf_question_owners(read_debconf("config.dat")))
    found.push_back(owner);
  /* Round 13 (U-6): a new package can ship templates without depending on
   * debconf. Check only: download those debs to a private directory and look
   * for a templates member. */
  if (inspect_debs) {
    std::vector<std::string> unknown;
    for (const auto& pkg : result.new_packages)
      if (std::find(found.begin(), found.end(), pkg.name) == found.end() &&
          valid_pin(pkg.name + "=" + pkg.new_version))
        unknown.push_back(pkg.name + "=" + pkg.new_version);
    if (!unknown.empty() && unknown.size() <= kTemplateProbeMax) {
      if (!debs_with_templates(unknown, found))
        return false;
    }
  }
  for (const auto& name : names)
    if (std::find(found.begin(), found.end(), name) != found.end() &&
        std::find(result.debconf_pkgs.begin(), result.debconf_pkgs.end(), name) ==
            result.debconf_pkgs.end())
      result.debconf_pkgs.push_back(name);
  std::sort(result.debconf_pkgs.begin(), result.debconf_pkgs.end());
  return true;
}

bool note_download_size(SimulateResult& result)
{
  if (result.packages.empty())
    return true;
  const std::string apt = apt_get_path();
  /* Round 11 (U-6): adopted kept-back packages and their new dependencies
   * are not in "upgrade". Ask for the same pinned install the Install button
   * runs, so the sizes and "After this operation" include them. */
  const bool pinned = !result.adopted_kept.empty() || !result.new_packages.empty();
  std::vector<std::string> store = {apt, kSimNoteOpt, kSimNoteVal, kSimNoteOpt, kQuietVal,
                                    "--print-uris", "-y", "-o", kNoRecommends};
  if (pinned) {
    store.push_back("install");
    for (const auto& pkg : result.packages)
      store.push_back(pkg.name + "=" + pkg.new_version);
    for (const auto& pkg : result.new_packages)
      store.push_back(pkg.name + "=" + pkg.new_version);
  } else {
    store.push_back("upgrade");
  }
  std::vector<const char*> argv;
  argv.reserve(store.size());
  for (const auto& arg : store)
    argv.push_back(arg.c_str());
  std::string out;
  std::string err;
  const AptClock clock = apt_clock(kDownloadSizeIdleSec, kDownloadSizeHardSec);
  const sig_atomic_t saved_commit = g_dpkg_committed;
  g_dpkg_committed = 0;
  const int rc = run_apt(argv, clock.idle_sec, clock.hard_sec, out, err, false, true);
  g_dpkg_committed = saved_commit;
  if (rc == -3 || stop_requested())
    return false;
  apply_download_details(result, out + "\n" + err);
  return true;
}

const char* lists_directory()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_LISTS_DIR");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return "/var/lib/apt/lists";
}

/* Non-root tests set this. Root always uses the system directory, so a
 * caller cannot point the helper at another tree. */
const char* check_state_directory()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_STATE_DIR");
    if (env != nullptr && env[0] == '/')
      return env;
    return nullptr;
  }
  return "/var/lib/lcos-updates";
}

void mix_hash(unsigned long long& hash, const std::string& text)
{
  for (unsigned char ch : text) {
    hash ^= ch;
    hash *= 1099511628211ull;
  }
}

std::string fingerprint_hex(unsigned long long hash)
{
  static const char* digits = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<std::size_t>(i)] = digits[hash & 0xfull];
    hash >>= 4;
  }
  return out;
}

bool release_filename(const char* name)
{
  const std::size_t n = std::strlen(name);
  return n >= 7 && std::strcmp(name + (n - 7), "Release") == 0;
}

/* Path, mtime, and size of each list file, plus the text of Release files.
 * Empty when the directory is missing or has no list files: the install
 * then takes the full apt-get update path. */
std::string lists_fingerprint()
{
  const char* dir = lists_directory();
  DIR* listing = opendir(dir);
  if (listing == nullptr)
    return {};
  std::vector<std::string> rows;
  std::vector<std::string> releases;
  while (const dirent* ent = readdir(listing)) {
    if (ent->d_name[0] == '\0' || ent->d_name[0] == '.')
      continue;
    if (std::strcmp(ent->d_name, "lock") == 0 || std::strcmp(ent->d_name, "partial") == 0)
      continue;
    const std::string path = std::string(dir) + "/" + ent->d_name;
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
      continue;
    std::ostringstream row;
    row << ent->d_name << "\t" << static_cast<long long>(st.st_mtim.tv_sec) << "\t"
        << static_cast<long long>(st.st_mtim.tv_nsec) << "\t" << static_cast<long long>(st.st_size)
        << "\n";
    rows.push_back(row.str());
    if (release_filename(ent->d_name))
      releases.push_back(read_limited(path.c_str(), 256 * 1024));
  }
  closedir(listing);
  if (rows.empty())
    return {};
  std::sort(rows.begin(), rows.end());
  std::sort(releases.begin(), releases.end());
  unsigned long long hash = 14695981039346656037ull;
  for (const auto& row : rows)
    mix_hash(hash, row);
  for (const auto& body : releases)
    mix_hash(hash, body);
  return fingerprint_hex(hash);
}

void mark_security(SimulateResult& result)
{
  const char* dir = lists_directory();
  DIR* listing = opendir(dir);
  std::vector<std::string> ids;
  if (listing != nullptr) {
    while (const dirent* ent = readdir(listing)) {
      if (ent->d_name[0] == '\0' || ent->d_name[0] == '.')
        continue;
      if (!release_filename(ent->d_name))
        continue;
      const std::string path = std::string(dir) + "/" + ent->d_name;
      struct stat st {};
      if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        continue;
      collect_security_ids(read_limited(path.c_str(), 256 * 1024), ids);
    }
    closedir(listing);
  }
  apply_security_ids(result.packages, ids);
}

struct CheckSnap {
  std::string fingerprint;
  std::vector<std::string> kept;
  std::vector<std::string> unclassified;
  std::vector<std::string> phased;
  std::vector<std::string> held;
  std::vector<std::string> adopted;
  std::vector<PackageUpgrade> added;
  std::vector<PackageUpgrade> fresh;
  std::vector<SimulateResult::KeptRemoval> removals;
};

bool good_snap_name(const std::string& name)
{
  return valid_pin(name + "=1");
}

std::string check_state_path()
{
  const char* dir = check_state_directory();
  if (dir == nullptr)
    return {};
  return std::string(dir) + "/last-check";
}

void save_check_snap(const SimulateResult& result)
{
  const char* dir = check_state_directory();
  const std::string fingerprint = lists_fingerprint();
  if (dir == nullptr || fingerprint.empty())
    return;
  if (mkdir(dir, 0700) != 0 && errno != EEXIST)
    return;
  const std::string path = std::string(dir) + "/last-check";
  const std::string tmp = path + ".tmp";
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
  if (fd < 0)
    return;
  std::ostringstream body;
  body << "FINGERPRINT " << fingerprint << "\n";
  for (const auto& name : result.kept_back) {
    if (good_snap_name(name))
      body << "KEPT " << name << "\n";
  }
  for (const auto& name : result.unclassified) {
    if (good_snap_name(name))
      body << "UNCLASSIFIED " << name << "\n";
  }
  for (const auto& name : result.phased) {
    if (good_snap_name(name))
      body << "PHASED " << name << "\n";
  }
  for (const auto& name : result.held) {
    if (good_snap_name(name))
      body << "HELD " << name << "\n";
  }
  for (const auto& name : result.adopted_kept) {
    if (good_snap_name(name))
      body << "ADOPTED " << name << "\n";
  }
  for (const auto& pkg : result.kept_upgrades) {
    if (valid_pin(pkg.name + "=" + pkg.new_version) && !pkg.old_version.empty() &&
        pkg.old_version != "-")
      body << "ADD " << pkg.name << " " << pkg.old_version << " " << pkg.new_version << "\n";
  }
  for (const auto& pkg : result.new_packages) {
    if (valid_pin(pkg.name + "=" + pkg.new_version))
      body << "NEW " << pkg.name << " " << pkg.new_version << "\n";
  }
  for (const auto& removal : result.kept_removals) {
    if (!good_snap_name(removal.package))
      continue;
    body << "REMOVE " << removal.package;
    for (const auto& victim : removal.removes) {
      if (good_snap_name(victim))
        body << " " << victim;
    }
    body << "\n";
  }
  const std::string text = body.str();
  const char* p = text.data();
  std::size_t left = text.size();
  bool ok = true;
  while (left > 0) {
    const ssize_t n = write(fd, p, left);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    p += n;
    left -= static_cast<std::size_t>(n);
  }
  if (ok && fchmod(fd, 0600) != 0)
    ok = false;
  if (close(fd) != 0)
    ok = false;
  if (!ok || rename(tmp.c_str(), path.c_str()) != 0)
    unlink(tmp.c_str());
}

bool load_check_snap(CheckSnap& snap)
{
  const std::string path = check_state_path();
  if (path.empty())
    return false;
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0)
    return false;
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return false;
  }
  std::string text;
  char buf[4096];
  while (text.size() < 1024 * 1024) {
    const ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      close(fd);
      return false;
    }
    if (n == 0)
      break;
    text.append(buf, static_cast<std::size_t>(n));
  }
  close(fd);
  snap = CheckSnap{};
  std::istringstream in(text);
  std::string line;
  bool saw_fp = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.compare(0, 12, "FINGERPRINT ") == 0) {
      snap.fingerprint = line.substr(12);
      if (snap.fingerprint.empty() || snap.fingerprint.size() > 64)
        return false;
      for (char ch : snap.fingerprint) {
        if (!std::isxdigit(static_cast<unsigned char>(ch)))
          return false;
      }
      saw_fp = true;
    } else if (line.compare(0, 5, "KEPT ") == 0) {
      const std::string name = line.substr(5);
      if (!good_snap_name(name))
        return false;
      snap.kept.push_back(name);
    } else if (line.compare(0, 13, "UNCLASSIFIED ") == 0) {
      const std::string name = line.substr(13);
      if (!good_snap_name(name))
        return false;
      snap.unclassified.push_back(name);
    } else if (line.compare(0, 7, "PHASED ") == 0) {
      const std::string name = line.substr(7);
      if (!good_snap_name(name))
        return false;
      snap.phased.push_back(name);
    } else if (line.compare(0, 5, "HELD ") == 0) {
      const std::string name = line.substr(5);
      if (!good_snap_name(name))
        return false;
      snap.held.push_back(name);
    } else if (line.compare(0, 8, "ADOPTED ") == 0) {
      const std::string name = line.substr(8);
      if (!good_snap_name(name))
        return false;
      snap.adopted.push_back(name);
    } else if (line.compare(0, 4, "ADD ") == 0) {
      std::istringstream ps(line.substr(4));
      PackageUpgrade pkg;
      if (!(ps >> pkg.name >> pkg.old_version >> pkg.new_version))
        return false;
      if (!valid_pin(pkg.name + "=" + pkg.new_version) || pkg.old_version.empty() ||
          pkg.old_version == "-")
        return false;
      snap.added.push_back(pkg);
    } else if (line.compare(0, 4, "NEW ") == 0) {
      std::istringstream ps(line.substr(4));
      PackageUpgrade pkg;
      pkg.old_version = "-";
      if (!(ps >> pkg.name >> pkg.new_version))
        return false;
      if (!valid_pin(pkg.name + "=" + pkg.new_version))
        return false;
      snap.fresh.push_back(pkg);
    } else if (line.compare(0, 7, "REMOVE ") == 0) {
      std::istringstream ps(line.substr(7));
      SimulateResult::KeptRemoval removal;
      if (!(ps >> removal.package) || !good_snap_name(removal.package))
        return false;
      std::string victim;
      while (ps >> victim) {
        if (!good_snap_name(victim))
          return false;
        removal.removes.push_back(victim);
      }
      snap.removals.push_back(removal);
    } else if (!line.empty()) {
      return false;
    }
  }
  return saw_fp;
}

std::vector<std::string> sorted_copy(std::vector<std::string> names)
{
  std::sort(names.begin(), names.end());
  return names;
}

bool same_names(std::vector<std::string> left, std::vector<std::string> right)
{
  return sorted_copy(std::move(left)) == sorted_copy(std::move(right));
}

bool classification_matches(const SimulateResult& sim, const CheckSnap& snap)
{
  std::vector<std::string> pending = snap.kept;
  for (const auto& removal : snap.removals)
    pending.push_back(removal.package);
  for (const auto& name : snap.unclassified)
    pending.push_back(name);
  for (const auto& name : snap.adopted)
    pending.push_back(name);
  return same_names(sim.kept_back, pending) && same_names(sim.held, snap.held) &&
         same_names(sim.phased, snap.phased);
}

void apply_classification(SimulateResult& sim, const CheckSnap& snap)
{
  sim.kept_back = snap.kept;
  sim.unclassified = snap.unclassified;
  sim.kept_removals = snap.removals;
  sim.held = snap.held;
  sim.phased = snap.phased;
  sim.adopted_kept = snap.adopted;
  sim.kept_upgrades = snap.added;
  sim.new_packages = snap.fresh;
  for (const auto& pkg : snap.added) {
    if (!package_named(sim.packages, pkg.name))
      sim.packages.push_back(pkg);
  }
  finish_adopted(sim);
}

void add_warning(std::string& warning, const std::string& note)
{
  if (note.empty())
    return;
  if (warning.empty())
    warning = note;
  else
    warning += "\n" + note;
}

const char kListsChanged[] = "Package lists changed since the check. Checking again.";

bool run_simulation(const std::string& apt, std::string& out, std::string& err, int& rc)
{
  const std::vector<const char*> sim_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, "-s", "-q",
                                             "upgrade"};
  const AptClock sim_clock = apt_clock(kSimulateIdleSec, kSimulateHardCapSec);
  rc = run_apt(sim_argv, sim_clock.idle_sec, sim_clock.hard_sec, out, err, false);
  return true;
}

std::string pin_for_message(const char* raw)
{
  if (raw == nullptr)
    return {};
  std::string pin(raw);
  if (pin.size() > 200)
    pin.resize(200);
  for (char& ch : pin) {
    if (ch == '\n' || ch == '\r' || static_cast<unsigned char>(ch) < 32)
      ch = '?';
  }
  return pin;
}

/* Round 15 (U-2): what apt-get autoremove would remove. Simulation only.
 * An error or timeout reports nothing rather than failing the job. */
std::vector<std::string> simulate_unused()
{
  const std::string apt = apt_get_path();
  std::string out;
  std::string err;
  const std::vector<const char*> argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, "-s", "-q", "autoremove"};
  const AptClock clock = apt_clock(kSimulateIdleSec, kSimulateHardCapSec);
  if (run_apt(argv, clock.idle_sec, clock.hard_sec, out, err, false) != 0)
    return {};
  return parse_autoremove(out + "\n" + err);
}

/* Round 15 (U-2): delete downloaded .debs from /var/cache/apt/archives once
 * they are installed, so they do not pile up release after release. Check
 * still downloads into the cache so Install can reuse them. Best effort. */
void clean_archive_cache()
{
  const std::string apt = apt_get_path();
  std::string out;
  std::string err;
  const std::vector<const char*> argv = {apt.c_str(), "-q", "clean"};
  const AptClock clock = apt_clock(kSimulateIdleSec, kSimulateHardCapSec);
  (void)run_apt(argv, clock.idle_sec, clock.hard_sec, out, err, false);
}

int do_simulate()
{
  if (stop_requested()) {
    emit_error("Update check was cancelled");
    return 1;
  }
  announce_ready();
  if (report_unfinished())
    return 1;
  emit_phase("refresh");

  std::string update_warning;
  if (!refresh_package_lists("Update check was cancelled",
                             "Timed out while running apt-get update", update_warning))
    return 1;
  if (stop_requested()) {
    emit_error("Update check was cancelled");
    return 1;
  }

  emit_phase("simulate");
  const std::string apt = apt_get_path();
  std::string out;
  std::string err;
  const std::vector<const char*> sim_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, "-s", "-q",
                                             "upgrade"};
  const AptClock sim_clock = apt_clock(kSimulateIdleSec, kSimulateHardCapSec);
  const int rc = run_apt(sim_argv, sim_clock.idle_sec, sim_clock.hard_sec, out, err, false);
  if (fail_apt(rc, out, err, "Update check was cancelled",
               "Timed out while simulating apt-get upgrade", update_warning) != 0)
    return 1;

  SimulateResult result = parse_apt_simulate(out + "\n" + err);
  note_holds(result);
  mark_security(result);
  if (!classify_kept_removals(result, nullptr, true, true)) {
    emit_error("Update check was cancelled");
    return 1;
  }
  if (!note_download_size(result) || !note_debconf(result, true)) {
    emit_error("Update check was cancelled");
    return 1;
  }
  if (!update_warning.empty())
    result.warning = update_warning;
  if (result.status != SimulateResult::Error)
    result.unused = simulate_unused();
  save_check_snap(result);
  emit(result);
  return result.status == SimulateResult::Error ? 1 : 0;
}

/* Root uses the real path. A non-root run (the tests) uses the override and
 * never touches the machine it is running on. */
const char* overridden_tool(const char* fallback, const char* env_key)
{
  if (geteuid() != 0) {
    const char* env = std::getenv(env_key);
    if (env != nullptr && env[0] == '/')
      return env;
    return nullptr;
  }
  return fallback;
}

bool safe_fs_name(const std::string& name)
{
  if (name.empty() || name.size() > 200 || name == "." || name == "..")
    return false;
  for (unsigned char c : name) {
    if (std::isalnum(c) || c == '.' || c == '_' || c == '+' || c == '-')
      continue;
    return false;
  }
  return true;
}

std::string link_basename(const std::string& path)
{
  char buf[4096];
  const ssize_t n = readlink(path.c_str(), buf, sizeof buf - 1);
  if (n <= 0)
    return {};
  buf[n] = '\0';
  std::string target(buf, static_cast<std::size_t>(n));
  while (!target.empty() && target.back() == '/')
    target.pop_back();
  const std::size_t slash = target.find_last_of('/');
  if (slash != std::string::npos)
    target = target.substr(slash + 1);
  return safe_fs_name(target) ? target : std::string();
}

std::string dir_override(const char* fallback, const char* env_key)
{
  if (geteuid() != 0) {
    const char* env = std::getenv(env_key);
    if (env != nullptr && env[0] == '/')
      return env;
    return {};
  }
  return fallback;
}

void read_block_slaves(const std::string& root, DiskTopology& topo)
{
  if (root.empty())
    return;
  DIR* dir = opendir(root.c_str());
  if (dir == nullptr)
    return;
  while (const dirent* ent = readdir(dir)) {
    const std::string name = ent->d_name;
    if (!safe_fs_name(name))
      continue;
    const std::string slaves_dir = root + "/" + name + "/slaves";
    DIR* slaves = opendir(slaves_dir.c_str());
    if (slaves == nullptr)
      continue;
    std::vector<std::string> names;
    while (const dirent* slave = readdir(slaves)) {
      const std::string slave_name = slave->d_name;
      if (safe_fs_name(slave_name))
        names.push_back(slave_name);
    }
    closedir(slaves);
    if (!names.empty())
      topo.slaves.emplace_back(name, std::move(names));
  }
  closedir(dir);
}

void read_mapper_aliases(const std::string& root, DiskTopology& topo)
{
  if (root.empty())
    return;
  DIR* dir = opendir(root.c_str());
  if (dir == nullptr)
    return;
  while (const dirent* ent = readdir(dir)) {
    const std::string name = ent->d_name;
    if (!safe_fs_name(name))
      continue;
    const std::string target = link_basename(root + "/" + name);
    if (!target.empty())
      topo.alias.emplace_back(name, target);
  }
  closedir(dir);
}

void read_by_id(const std::string& root, DiskTopology& topo)
{
  if (root.empty())
    return;
  DIR* dir = opendir(root.c_str());
  if (dir == nullptr)
    return;
  while (const dirent* ent = readdir(dir)) {
    const std::string name = ent->d_name;
    if (!safe_fs_name(name))
      continue;
    const std::string target = link_basename(root + "/" + name);
    if (!target.empty())
      topo.by_id.emplace_back(name, target);
  }
  closedir(dir);
}

DiskTopology read_disk_topology()
{
  DiskTopology topo;
  read_block_slaves(dir_override("/sys/class/block", "LCOS_UPDATES_SYS_BLOCK"), topo);
  read_mapper_aliases(dir_override("/dev/mapper", "LCOS_UPDATES_DEV_MAPPER"), topo);
  read_by_id(dir_override("/dev/disk/by-id", "LCOS_UPDATES_DISK_BY_ID"), topo);
  return topo;
}

bool grub_bios_core_present()
{
  const char* path = "/boot/grub/i386-pc/core.img";
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_GRUB_CORE");
    if (env == nullptr || env[0] != '/')
      return false;
    path = env;
  }
  struct stat st {};
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int run_short_tool(const std::vector<const char*>& argv, std::string& out, std::string& err)
{
  const AptClock clock = apt_clock(30, 60);
  return run_apt(argv, clock.idle_sec, clock.hard_sec, out, err, false, false, false);
}

/* 0 written, -3 cancelled, 1 failed. The record is the same line the
 * tested repair uses: grub-pc grub-pc/install_devices multiselect <disk>. */
int write_grub_install_devices(const std::vector<std::string>& devices)
{
  const std::string line = grub_pc_debconf_line(devices);
  if (line.empty())
    return 1;
  const char* tool = overridden_tool("/usr/bin/debconf-set-selections", "LCOS_UPDATES_DEBCONF_SET_SELECTIONS");
  if (tool == nullptr)
    return 1;
  char tmpl[] = "/tmp/lcos-grub-XXXXXX";
  const int fd = mkstemp(tmpl);
  if (fd < 0)
    return 1;
  const std::string body = line + "\n";
  const char* p = body.data();
  std::size_t left = body.size();
  bool stored = true;
  while (left > 0) {
    const ssize_t n = write(fd, p, left);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      stored = false;
      break;
    }
    p += n;
    left -= static_cast<std::size_t>(n);
  }
  if (stored && fsync(fd) != 0)
    stored = false;
  close(fd);
  if (!stored) {
    unlink(tmpl);
    return 1;
  }
  const std::vector<const char*> argv = {tool, tmpl};
  std::string out;
  std::string err;
  const int rc = run_short_tool(argv, out, err);
  unlink(tmpl);
  if (rc == -3)
    return -3;
  return rc == 0 ? 0 : 1;
}

enum class GrubPrep { Skip, Set, Unknown, Cancelled };

/* Before Install and before Repair. UEFI-only machines (no i386 core.img)
 * and a debconf value that is already set are left alone. install_devices_empty
 * is never written. */
GrubPrep prepare_grub_pc()
{
  if (geteuid() != 0) {
    const char* probe_env = std::getenv("LCOS_UPDATES_GRUB_PROBE");
    if (probe_env == nullptr || probe_env[0] != '/')
      return GrubPrep::Skip;
  }
  if (stop_requested())
    return GrubPrep::Cancelled;
  if (!grub_pc_package_present(read_limited(dpkg_status_path(), 64 * 1024 * 1024)))
    return GrubPrep::Skip;
  if (!grub_bios_core_present())
    return GrubPrep::Skip;

  const std::string current = grub_pc_install_devices_value(read_debconf("config.dat"));
  GrubPcFacts facts;
  facts.package_present = true;
  facts.bios_core_img = true;
  facts.install_devices = current;
  if (current.empty()) {
    const char* probe = overridden_tool("/usr/sbin/grub-probe", "LCOS_UPDATES_GRUB_PROBE");
    if (probe == nullptr) {
      facts.probe_ok = false;
    } else {
      const std::vector<const char*> argv = {probe, "-t", "disk", "/boot/grub"};
      std::string out;
      std::string err;
      const int rc = run_short_tool(argv, out, err);
      if (rc == -3 || stop_requested())
        return GrubPrep::Cancelled;
      facts.probe_ok = rc == 0;
      facts.probe_output = out;
      if (facts.probe_ok)
        facts.topo = read_disk_topology();
    }
  }
  const GrubPcDecision decision = decide_grub_pc(facts);
  if (!decision.log.empty())
    write_all_fd(STDERR_FILENO, "NOTE " + decision.log + "\n");
  if (decision.action != GrubPcAction::Set)
    return decision.action == GrubPcAction::Unknown ? GrubPrep::Unknown : GrubPrep::Skip;
  if (stop_requested())
    return GrubPrep::Cancelled;
  const int wrote = write_grub_install_devices(decision.devices);
  if (wrote == -3)
    return GrubPrep::Cancelled;
  if (wrote != 0) {
    write_all_fd(STDERR_FILENO, "NOTE grub-pc: could not record the boot disk\n");
    return GrubPrep::Unknown;
  }
  return GrubPrep::Set;
}

int do_upgrade(const std::vector<std::string>& pins)
{
  if (stop_requested()) {
    emit_error("Install was cancelled");
    return 1;
  }
  announce_ready();
  if (report_unfinished())
    return 1;

  /* Reuse the check when the list files still match it. The safety
   * simulation and the name=version pins still run. A different list, or a
   * kept-back set the check did not classify, takes the full path. */
  CheckSnap snap;
  const bool have_check = load_check_snap(snap);
  const std::string lists_now = lists_fingerprint();
  const bool lists_same =
      have_check && !snap.fingerprint.empty() && !lists_now.empty() && snap.fingerprint == lists_now;
  std::string fallback_note;

  std::string update_warning;
  if (!lists_same) {
    if (have_check)
      fallback_note = kListsChanged;
    emit_phase("refresh");
    if (!refresh_package_lists("Install was cancelled",
                               "Timed out while refreshing package lists", update_warning))
      return 1;
    if (stop_requested()) {
      emit_error("Install was cancelled");
      return 1;
    }
  }

  /* Confirm the reviewed set. A different set is returned and nothing is installed. */
  emit_phase("simulate");
  const std::string apt = apt_get_path();
  std::string out;
  std::string err;
  int rc = 0;
  run_simulation(apt, out, err, rc);
  if (fail_apt(rc, out, err, "Install was cancelled",
               "Timed out while simulating apt-get upgrade", update_warning) != 0)
    return 1;

  SimulateResult sim = parse_apt_simulate(out + "\n" + err);
  note_holds(sim);
  mark_security(sim);
  const bool reuse = lists_same && classification_matches(sim, snap);
  if (reuse) {
    apply_classification(sim, snap);
  } else {
    if (have_check)
      fallback_note = kListsChanged;
    /* Lists matched, but the kept-back set did not. Run the update that was
     * skipped, then simulate and classify again. */
    if (lists_same && have_check) {
      emit_phase("refresh");
      if (!refresh_package_lists("Install was cancelled",
                                 "Timed out while refreshing package lists", update_warning))
        return 1;
      if (stop_requested()) {
        emit_error("Install was cancelled");
        return 1;
      }
      emit_phase("simulate");
      out.clear();
      err.clear();
      run_simulation(apt, out, err, rc);
      if (fail_apt(rc, out, err, "Install was cancelled",
                   "Timed out while simulating apt-get upgrade", update_warning) != 0)
        return 1;
      sim = parse_apt_simulate(out + "\n" + err);
      note_holds(sim);
      mark_security(sim);
    }
    if (!classify_kept_removals(sim, nullptr, true, true)) {
      emit_error("Install was cancelled");
      return 1;
    }
  }
  add_warning(sim.warning, fallback_note);
  if (sim.status == SimulateResult::Error) {
    std::string msg = sim.error_msg.empty() ? first_error_line(out, err) : sim.error_msg;
    if (!update_warning.empty())
      msg = update_warning + "\n" + msg;
    emit_error(msg);
    return 1;
  }
  std::vector<PackageUpgrade> reviewed = sim.packages;
  reviewed.insert(reviewed.end(), sim.new_packages.begin(), sim.new_packages.end());
  if (!same_package_set(reviewed, pins)) {
    sim.install_skipped = true;
    std::string note =
        "The package list changed after refreshing indexes. Nothing was installed.";
    add_warning(note, fallback_note);
    if (!update_warning.empty())
      note = update_warning + "\n" + note;
    sim.warning = note;
    emit(sim);
    return 0;
  }

  if (!note_debconf(sim, false)) {
    emit_error("Install was cancelled");
    return 1;
  }

  /* A BIOS install with an empty grub-pc/install_devices fails its postinst
   * under DEBIAN_FRONTEND=noninteractive. Set the disk before apt asks dpkg
   * to configure. A machine that still cannot be recognised installs anyway;
   * the failure tells the user to click Repair. */
  const GrubPrep seeded = prepare_grub_pc();
  if (seeded == GrubPrep::Cancelled) {
    emit_error("Install was cancelled");
    return 1;
  }

  /* Keep existing conffiles; never block on TTY conffile prompts.
   * Install only the reviewed name=version pins. Not dist-upgrade. */
  std::vector<std::string> argv_store;
  argv_store.push_back(apt);
  argv_store.push_back(kSimNoteOpt);
  argv_store.push_back(kSimNoteVal);
  argv_store.push_back(kSimNoteOpt);
  argv_store.push_back(kQuietVal);
  argv_store.push_back("-y");
  argv_store.push_back("-o");
  argv_store.push_back(kConfdef);
  argv_store.push_back("-o");
  argv_store.push_back(kConfold);
  argv_store.push_back("-o");
  argv_store.push_back(kNoRecommends);
  /* Round 15 (U-2): apt-get keeps installed debs by default; do not. */
  argv_store.push_back("-o");
  argv_store.push_back("APT::Keep-Downloaded-Packages=false");
  /* Round 1 QA (M1): apt-get itself must refuse to remove a package, as
   * Repair already does. The reviewed pins were checked one at a time; if
   * the combined set would remove something, the install fails instead. */
  argv_store.push_back("--no-remove");
  argv_store.push_back("install");
  /* New packages are not installed yet, so --only-upgrade would skip them.
   * The reviewed pins are the whole set, including those new packages. */
  if (sim.new_packages.empty())
    argv_store.push_back("--only-upgrade");
  for (const auto& pin : pins)
    argv_store.push_back(pin);
  std::vector<const char*> up_argv;
  up_argv.reserve(argv_store.size());
  for (const auto& arg : argv_store)
    up_argv.push_back(arg.c_str());

  out.clear();
  err.clear();
  emit_phase("download");
  const RebootSnap reboot_before = snapshot_reboot();
  /* Round 13: what debconf held before, to report only new or changed
   * answers afterwards (U-2), including password questions (U-1). */
  const std::vector<DebconfQuestion> debconf_before =
      debconf_snapshot(read_debconf("config.dat"), read_debconf("passwords.dat"));
  const AptClock up_clock = apt_clock(kUpgradeIdleSec, kUpgradeHardCapSec);
  g_debconf_mark_seen = true;
  rc = run_apt(up_argv, up_clock.idle_sec, up_clock.hard_sec, out, err, true);
  g_debconf_mark_seen = false;
  /* Defence in depth: a trace line can only appear if something else turned
   * debugging on; it is still never forwarded. */
  out = strip_debconf_trace(out);
  err = strip_debconf_trace(err);
  std::vector<SimulateResult::DebconfAnswer> answers;
  const std::string config_after = read_debconf("config.dat");
  const std::vector<DebconfQuestion> debconf_after =
      debconf_snapshot(config_after, read_debconf("passwords.dat"));
  const std::vector<DebconfInput> debconf_asked = debconf_newly_seen(debconf_before, debconf_after);
  if (!debconf_asked.empty())
    answers = debconf_auto_answers(debconf_asked, debconf_before, debconf_after,
                                   read_debconf("templates.dat"), debconf_priority(config_after));
  /* U-4: a failed install still says what it answered. */
  g_error_answers = answers;
  if (fail_apt(rc, out, err, "Install was cancelled", "Timed out while installing updates",
               update_warning) != 0)
    return 1;
  g_error_answers.clear();

  const SimulateResult parsed = parse_apt_simulate(out + "\n" + err);
  SimulateResult result;
  result.kept_back = parsed.kept_back;
  result.phased = parsed.phased;
  result.held = parsed.held;
  note_holds(result);
  carry_simulation(result, sim);
  std::vector<std::string> already = sim.kept_back;
  for (const auto& removal : sim.kept_removals)
    already.push_back(removal.package);
  for (const auto& name : sim.unclassified)
    already.push_back(name);
  /* The install already finished. Do not turn a closed pipe into a cancel,
   * and do not probe a name the pre-install pass already classified. */
  classify_kept_removals(result, &already, false, false);
  result.not_upgraded_count = parsed.not_upgraded_count;
  result.upgraded_count = parsed.upgraded_count;
  result.conffiles_kept = parsed.conffiles_kept;
  result.packages = parsed.packages;
  result.warning = update_warning;
  add_warning(result.warning, fallback_note);
  const bool summary_seen = parsed.upgraded_count >= 0 || parsed.not_upgraded_count >= 0;
  result.summary_missing = !summary_seen;
  const bool kept = !result.kept_back.empty() || !result.phased.empty() || !result.held.empty() ||
                    !result.kept_removals.empty() || result.not_upgraded_count > 0;
  if (kept && parsed.upgraded_count <= 0 && parsed.packages.empty())
    result.status = SimulateResult::KeptBack;
  else
    result.status = SimulateResult::Success;
  note_reboot_delta(result, reboot_before);
  /* Round 15 (U-1): kernels, firmware and microcode need a restart even when
   * no package script wrote /var/run/reboot-required. */
  note_transaction_reboot(result, pins);
  clean_archive_cache();
  result.unused = simulate_unused();
  /* Round 12 (U-1): report what the non-interactive frontend answered. */
  result.debconf_pkgs = sim.debconf_pkgs;
  result.debconf_answers = answers;
  emit(result);
  return 0;
}

/* Names of packages a simulated "apt-get -s -f install" would remove. Both
 * the REMOVED section and "Remv" plan lines count. */
std::vector<std::string> repair_removals(const std::string& text, const InstallPlan& plan)
{
  std::vector<std::string> names = plan.removed;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (line.compare(0, 5, "Remv ") != 0)
      continue;
    std::istringstream ps(line.substr(5));
    std::string name;
    if (ps >> name && std::find(names.begin(), names.end(), name) == names.end())
      names.push_back(name);
  }
  return names;
}

std::string join_names(const std::vector<std::string>& names)
{
  std::string out;
  for (std::size_t i = 0; i < names.size() && i < 20; ++i) {
    if (!out.empty())
      out += ", ";
    out += pin_for_message(names[i].c_str());
  }
  if (names.size() > 20)
    out += ", …";
  return out;
}

/* Round 11 (U-3): first_error_line is worded for an install. A repair drops
 * the install sentences and says once which packages are still unfinished. */
std::string strip_install_wording(const std::string& msg)
{
  std::istringstream in(msg);
  std::string line;
  std::string out;
  while (std::getline(in, line)) {
    if (line == kUpgradeUnfinished || line == kFreeSpace || line == kDpkgRecovery ||
        line == kClickRepair)
      continue;
    if (!out.empty())
      out += "\n";
    out += line;
  }
  return out;
}

std::string repair_failure_message(int rc, const std::string& out, const std::string& err)
{
  /* Round 11 (U-2): another apt or dpkg holds the lock. Nothing was tried,
   * so this is not a failed repair and Repair is not offered again yet. */
  if (error_says_locked(err + "\n" + out))
    return kAnotherInstaller;
  if (rc == -2)
    return "Timed out while repairing packages.";
  const std::vector<std::string> left = current_unfinished();
  std::string msg = "Repair could not finish setting up ";
  msg += left.empty() ? std::string("all packages") : join_names(left);
  msg += ".";
  std::string detail = rc > 0 ? strip_install_wording(first_error_line(out, err)) : std::string();
  if (detail == "apt-get failed")
    detail.clear();
  if (!detail.empty())
    msg += "\n" + detail;
  if (rc == -1 || rc == 127)
    msg += "\nCould not run dpkg.";
  msg += "\nClick Repair to try again.";
  return msg;
}

/* Round 10 (U-1): finish an interrupted or failed install.
 * 1. dpkg --configure -a (confdef/confold, stdin /dev/null, noninteractive).
 * 2. apt-get -s -f install. Any removal or downgrade refuses the repair, in
 *    the same adds-only spirit as the kept-back probes. Nothing is removed.
 * 3. apt-get -f install --no-remove, without Recommends. Never dist-upgrade.
 * Once step 1 starts, the repair is committed: cancel, EOF and SIGTERM do not
 * stop it, the same as an install whose dpkg has started. */
int do_repair()
{
  if (stop_requested()) {
    emit_error("Repair was cancelled");
    return 1;
  }
  announce_ready();

  /* Same preseed as Install. The package that failed may be half-configured;
   * that still counts as grub-pc being on the system. */
  const GrubPrep seeded = prepare_grub_pc();
  if (seeded == GrubPrep::Cancelled) {
    emit_error("Repair was cancelled");
    return 1;
  }

  const std::string dpkg = dpkg_path();
  const AptClock clock = apt_clock(kUpgradeIdleSec, kUpgradeHardCapSec);
  std::string out;
  std::string err;

  /* Round 14 (U-4): dpkg --configure -a and the dependency fix answer setup
   * questions non-interactively too; report them like an install does. */
  const std::vector<DebconfQuestion> debconf_before =
      debconf_snapshot(read_debconf("config.dat"), read_debconf("passwords.dat"));
  auto note_answers = [&debconf_before]() {
    const std::string config_after = read_debconf("config.dat");
    const std::vector<DebconfQuestion> debconf_after =
        debconf_snapshot(config_after, read_debconf("passwords.dat"));
    const std::vector<DebconfInput> asked = debconf_newly_seen(debconf_before, debconf_after);
    g_error_answers.clear();
    if (!asked.empty())
      g_error_answers = debconf_auto_answers(asked, debconf_before, debconf_after,
                                             read_debconf("templates.dat"), debconf_priority(config_after));
  };

  emit_phase("configure");
  g_dpkg_committed = 1;
  g_stop = 0;
  write_all_fd(STDERR_FILENO, "DPKG_STARTED\n");
  const std::vector<const char*> cfg_argv = {dpkg.c_str(), "--force-confdef", "--force-confold",
                                             "--configure", "-a"};
  g_debconf_mark_seen = true;
  int rc = run_apt(cfg_argv, clock.idle_sec, clock.hard_sec, out, err, false, true, false);
  g_debconf_mark_seen = false;
  out = strip_debconf_trace(out);
  err = strip_debconf_trace(err);
  note_answers();
  /* The preseed can miss a disk that only shows up once configure has been
   * attempted, and a value written above can still be unread if configure
   * raced it. Detect again and run configure once more. A disk that still
   * cannot be named is reported with the command to run by hand; another
   * Repair would only repeat this. */
  if (rc != 0 && grub_pc_configure_failed(out + "\n" + err)) {
    const GrubPrep again = prepare_grub_pc();
    if (again == GrubPrep::Cancelled) {
      emit_error("Repair was cancelled");
      return 1;
    }
    if (again == GrubPrep::Unknown) {
      emit_error(grub_pc_manual_message());
      return 1;
    }
    out.clear();
    err.clear();
    emit_phase("configure");
    g_dpkg_committed = 1;
    g_stop = 0;
    write_all_fd(STDERR_FILENO, "DPKG_STARTED\n");
    g_debconf_mark_seen = true;
    rc = run_apt(cfg_argv, clock.idle_sec, clock.hard_sec, out, err, false, true, false);
    g_debconf_mark_seen = false;
    out = strip_debconf_trace(out);
    err = strip_debconf_trace(err);
    note_answers();
  }
  if (rc != 0) {
    emit_error(repair_failure_message(rc, out, err));
    return 1;
  }

  emit_phase("simulate");
  const std::string apt = apt_get_path();
  out.clear();
  err.clear();
  const std::vector<const char*> sim_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, "-o",
                                             kNoRecommends, "-s", "-q", "-f", "install"};
  const AptClock sim_clock = apt_clock(kSimulateIdleSec, kSimulateHardCapSec);
  rc = run_apt(sim_argv, sim_clock.idle_sec, sim_clock.hard_sec, out, err, false);
  if (rc != 0) {
    if (error_says_locked(err + "\n" + out)) {
      emit_error(kAnotherInstaller);
      return 1;
    }
    std::string msg = "Repair finished configuring packages, but could not fix missing dependencies.\n";
    msg += strip_install_wording(first_error_line(out, err));
    emit_error(msg);
    return 1;
  }
  const std::string sim_text = out + "\n" + err;
  const InstallPlan plan = parse_install_plan(sim_text);
  const std::vector<std::string> removals = repair_removals(sim_text, plan);
  if (!removals.empty() || !plan.downgraded.empty() || plan.remove_count > 0 ||
      plan.downgrade_count > 0) {
    std::string msg = "Repair stopped: fixing the dependencies would ";
    if (!removals.empty() || plan.remove_count > 0)
      msg += "remove " + (removals.empty() ? std::string("packages") : join_names(removals));
    else
      msg += "downgrade " + join_names(plan.downgraded);
    msg += ". Nothing was removed.\nAsk for help before removing packages.";
    emit_error(msg);
    return 1;
  }

  SimulateResult result;
  result.status = SimulateResult::Success;
  if (!plan.inst.empty() || !plan.newly.empty()) {
    emit_phase("repair");
    out.clear();
    err.clear();
    const std::vector<const char*> fix_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, kSimNoteOpt,
                                               kQuietVal,  "-y",        "-o",        kConfdef,
                                               "-o",       kConfold,    "-o",        kNoRecommends,
                                               "--no-remove", "-f",     "install"};
    g_debconf_mark_seen = true;
    rc = run_apt(fix_argv, clock.idle_sec, clock.hard_sec, out, err, true);
    g_debconf_mark_seen = false;
    out = strip_debconf_trace(out);
    err = strip_debconf_trace(err);
    note_answers();
    if (rc != 0) {
      if (error_says_locked(err + "\n" + out)) {
        emit_error(kAnotherInstaller);
        return 1;
      }
      std::string msg = "Repair could not fix missing dependencies.\n";
      msg += strip_install_wording(first_error_line(out, err));
      emit_error(msg);
      return 1;
    }
    const SimulateResult parsed = parse_apt_simulate(out + "\n" + err);
    result.conffiles_kept = parsed.conffiles_kept;
    result.upgraded_count = parsed.upgraded_count;
  }
  result.debconf_answers = g_error_answers;
  g_error_answers.clear();
  clean_archive_cache();
  emit(result);
  return 0;
}

/* Round 15 (U-2): "Remove Unused Packages". The GUI passes the names it
 * showed; the helper simulates autoremove again and refuses unless that
 * set is exactly the same, and unless the plan only removes. Never purges,
 * never installs. */
bool valid_package_name(const std::string& name)
{
  if (name.empty() || name.size() > 200)
    return false;
  const unsigned char first = static_cast<unsigned char>(name[0]);
  if (!std::islower(first) && !std::isdigit(first))
    return false;
  std::size_t colons = 0;
  for (char ch : name) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == ':') {
      if (++colons > 1)
        return false;
      continue;
    }
    if (!std::islower(c) && !std::isdigit(c) && c != '+' && c != '-' && c != '.')
      return false;
  }
  return name.back() != ':';
}

int do_cleanup(const std::vector<std::string>& names)
{
  if (stop_requested()) {
    emit_error("Cleanup was cancelled");
    return 1;
  }
  announce_ready();
  if (report_unfinished())
    return 1;
  emit_phase("simulate");
  const std::string apt = apt_get_path();
  std::string out;
  std::string err;
  const std::vector<const char*> sim_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, "-s", "-q", "autoremove"};
  const AptClock sim_clock = apt_clock(kSimulateIdleSec, kSimulateHardCapSec);
  int rc = run_apt(sim_argv, sim_clock.idle_sec, sim_clock.hard_sec, out, err, false);
  if (rc != 0) {
    if (error_says_locked(err + "\n" + out)) {
      emit_error(kAnotherInstaller);
      return 1;
    }
    emit_error("Could not check which packages are unused.\n" + strip_install_wording(first_error_line(out, err)));
    return 1;
  }
  const std::string sim_text = out + "\n" + err;
  const InstallPlan plan = parse_install_plan(sim_text);
  const std::vector<std::string> now = parse_autoremove(sim_text);
  if (!plan.inst.empty() || !plan.newly.empty() || !plan.downgraded.empty() || plan.downgrade_count > 0) {
    emit_error("Nothing was removed: removing unused packages would also change other packages.");
    return 1;
  }
  if (!same_names(now, names)) {
    SimulateResult changed;
    changed.status = SimulateResult::Error;
    changed.error_msg = "The list of unused packages changed. Nothing was removed.";
    changed.unused = now;
    emit(changed);
    return 1;
  }
  if (stop_requested()) {
    emit_error("Cleanup was cancelled");
    return 1;
  }
  emit_phase("remove");
  g_dpkg_committed = 1;
  g_stop = 0;
  write_all_fd(STDERR_FILENO, "DPKG_STARTED\n");
  out.clear();
  err.clear();
  const AptClock clock = apt_clock(kUpgradeIdleSec, kUpgradeHardCapSec);
  const std::vector<const char*> rm_argv = {apt.c_str(), kSimNoteOpt, kSimNoteVal, kSimNoteOpt, kQuietVal,
                                            "-y",        "-o",        kConfdef,    "-o",        kConfold,
                                            "autoremove"};
  g_debconf_mark_seen = true;
  rc = run_apt(rm_argv, clock.idle_sec, clock.hard_sec, out, err, true);
  g_debconf_mark_seen = false;
  out = strip_debconf_trace(out);
  err = strip_debconf_trace(err);
  if (rc != 0) {
    if (error_says_locked(err + "\n" + out)) {
      emit_error(kAnotherInstaller);
      return 1;
    }
    emit_error("Could not remove unused packages.\n" + strip_install_wording(first_error_line(out, err)));
    return 1;
  }
  clean_archive_cache();
  SimulateResult result;
  result.status = SimulateResult::Success;
  result.removed_unused = static_cast<int>(names.size());
  result.unused = simulate_unused();
  emit(result);
  return 0;
}

/* Round 11 (editor request): the check action uses auth_admin_keep, so for
 * a few minutes after a password a check can start without one. Polkit keeps
 * that authorization for the session, not for one program. Under pkexec the
 * helper's parent is the program that ran pkexec; a check is refused unless
 * that is the Updates app run by the same user. This is a speed bump, not a
 * boundary: a program running as the user can still drive the real app.
 * Install and repair keep auth_admin and are not affected. */
const char* expected_caller()
{
  if (geteuid() != 0) {
    const char* env = std::getenv("LCOS_UPDATES_CALLER_EXE");
    if (env != nullptr && env[0] == '/')
      return env;
  }
  return "/usr/bin/lcos-updates";
}

bool caller_is_updates_app()
{
  const char* pk_uid = std::getenv("PKEXEC_UID");
  /* Not started through pkexec (root shell, tests): nothing cached to abuse. */
  if (pk_uid == nullptr || pk_uid[0] == '\0')
    return true;
  char* end = nullptr;
  errno = 0;
  const unsigned long uid = std::strtoul(pk_uid, &end, 10);
  if (errno != 0 || end == pk_uid || *end != '\0')
    return false;
  const pid_t parent = getppid();
  if (parent <= 1)
    return false;
  char link[64];
  std::snprintf(link, sizeof link, "/proc/%d/exe", static_cast<int>(parent));
  char exe[4096];
  const ssize_t n = readlink(link, exe, sizeof exe - 1);
  if (n <= 0)
    return false;
  exe[n] = '\0';
  /* An upgrade of this package replaces the running binary. */
  std::string got(exe);
  const std::string deleted = " (deleted)";
  if (got.size() > deleted.size() && got.compare(got.size() - deleted.size(), deleted.size(), deleted) == 0)
    got.resize(got.size() - deleted.size());
  if (got != expected_caller())
    return false;
  char dir[64];
  std::snprintf(dir, sizeof dir, "/proc/%d", static_cast<int>(parent));
  struct stat st {};
  if (stat(dir, &st) != 0)
    return false;
  return static_cast<unsigned long>(st.st_uid) == uid;
}

} // namespace

int main(int argc, char** argv)
{
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa {};
  sa.sa_handler = on_stop_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGHUP, &sa, nullptr);

  if (argc < 2 || argv[1] == nullptr) {
    emit_error("refused: helper accepts only simulate, upgrade, repair or cleanup");
    return 2;
  }

  struct stat st {};
  if (fstat(STDIN_FILENO, &st) == 0 && S_ISFIFO(st.st_mode)) {
    const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0)
      fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    g_cancel_fd = STDIN_FILENO;
  }

  remove_stale_probe_dirs();

  const std::string cmd = argv[1];
  if (cmd == "simulate") {
    if (argc != 2) {
      emit_error("refused: helper accepts only simulate, upgrade, repair or cleanup");
      return 2;
    }
    if (!caller_is_updates_app()) {
      emit_error("refused: checks can only be started from Updates");
      return 2;
    }
    return do_simulate();
  }
  if (cmd == "repair") {
    if (argc != 2) {
      emit_error("refused: repair takes no arguments");
      return 2;
    }
    return do_repair();
  }
  if (cmd == "cleanup") {
    std::vector<std::string> names;
    for (int i = 2; i < argc; ++i) {
      if (argv[i] == nullptr || !valid_package_name(argv[i])) {
        emit_error("refused: invalid package name");
        return 2;
      }
      names.emplace_back(argv[i]);
    }
    if (names.empty() || names.size() > 4096) {
      emit_error("refused: cleanup requires the reviewed package list");
      return 2;
    }
    return do_cleanup(names);
  }
  if (cmd == "upgrade") {
    std::vector<std::string> pins;
    for (int i = 2; i < argc; ++i) {
      if (argv[i] == nullptr || !valid_pin(argv[i])) {
        const std::string shown = pin_for_message(argv[i]);
        if (shown.empty())
          emit_error("refused: invalid package pin");
        else
          emit_error("refused: invalid package pin " + shown);
        return 2;
      }
      pins.emplace_back(argv[i]);
    }
    if (pins.empty()) {
      emit_error("refused: upgrade requires the reviewed package list");
      return 2;
    }
    if (pins.size() > 4096) {
      emit_error("refused: too many packages");
      return 2;
    }
    std::vector<std::string> sorted = pins;
    std::sort(sorted.begin(), sorted.end());
    if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) {
      std::string dup;
      for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1]) {
          dup = sorted[i];
          break;
        }
      }
      emit_error(dup.empty() ? "refused: invalid package pin"
                             : "refused: invalid package pin " + pin_for_message(dup.c_str()));
      return 2;
    }
    return do_upgrade(pins);
  }
  emit_error("refused: helper accepts only simulate, upgrade, repair or cleanup");
  return 2;
}
