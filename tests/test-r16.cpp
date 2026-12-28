/* Round 2 QA regression tests (lcos-updates 1.1.0-5).
 * M2-2 apt error text never shows the suite codename.
 * L2-1 apt's --no-remove refusal is shown in plain language, with names.
 * L2-2 a zero epoch ("0:2.0-1") matches no epoch ("2.0-1").
 * Copyright (C) 2026 LCOS
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "tmpdir-cleanup.hpp"
#include "apt-parse.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

static int g_fails = 0;

static void expect(bool ok, const std::string& what)
{
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_fails;
  } else {
    std::printf("ok: %s\n", what.c_str());
  }
}

static std::string lower(std::string s)
{
  for (char& c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

static bool has_codename(const std::string& s)
{
  return lower(s).find("excalibur") != std::string::npos;
}

static bool has(const std::string& hay, const char* needle)
{
  return hay.find(needle) != std::string::npos;
}

static void write_file(const std::string& path, const std::string& body, mode_t mode = 0644)
{
  std::ofstream(path) << body;
  chmod(path.c_str(), mode);
}

struct HelperRun {
  int status = -1;
  std::string out;
  std::string err;
};

static HelperRun run_helper(const char* helper, const std::vector<std::string>& args,
                            const std::vector<std::pair<std::string, std::string>>& env)
{
  HelperRun run;
  int out_pipe[2];
  int err_pipe[2];
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0)
    return run;
  const pid_t pid = fork();
  if (pid == 0) {
    for (const auto& kv : env)
      setenv(kv.first.c_str(), kv.second.c_str(), 1);
    const int devnull = open("/dev/null", O_RDONLY);
    dup2(devnull, 0);
    dup2(out_pipe[1], 1);
    dup2(err_pipe[1], 2);
    close(out_pipe[0]);
    close(err_pipe[0]);
    std::vector<char*> av;
    av.push_back(const_cast<char*>(helper));
    for (const auto& a : args)
      av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    execv(helper, av.data());
    _exit(127);
  }
  close(out_pipe[1]);
  close(err_pipe[1]);
  auto drain = [](int fd) {
    std::string s;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
      s.append(buf, static_cast<std::size_t>(n));
    close(fd);
    return s;
  };
  run.out = drain(out_pipe[0]);
  run.err = drain(err_pipe[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  run.status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  return run;
}

/* Fake apt-get. LCOS_STUB_CASE picks the failure. */
static const char kStubApt[] = R"SH(#!/bin/sh
sim=0; inst=0
for a in "$@"; do
  [ "$a" = "-s" ] && sim=1
  [ "$a" = "install" ] && inst=1
done
case "$*" in *" update"|update) echo "Hit:1 http://deb.example stable InRelease"; exit 0;; esac
which=$(cat "$(dirname "$0")/case" 2>/dev/null)
case "$which" in
  fetch-error)
    echo "Err:1 http://deb.devuan.org/merged excalibur InRelease" >&2
    echo "  Could not connect to deb.devuan.org:80 (0.0.0.0). - connect (111: Connection refused)" >&2
    echo "E: Failed to fetch http://deb.devuan.org/merged/dists/excalibur/InRelease  Could not connect to deb.devuan.org:80 (0.0.0.0). - connect (111: Connection refused)" >&2
    echo "E: Some index files failed to download. They have been ignored, or old ones used instead." >&2
    exit 100;;
esac
if [ $inst = 1 ] && [ $sim = 0 ] && [ "$which" = "no-remove" ]; then
  echo "Reading package lists..."
  echo "Building dependency tree..."
  echo "The following packages will be REMOVED:"
  echo "  qa-old"
  echo "E: Packages need to be removed but remove is disabled." >&2
  exit 100
fi
if [ $inst = 1 ] && [ $sim = 0 ] && [ "$which" = "no-remove-bare" ]; then
  echo "E: Packages need to be removed but remove is disabled." >&2
  exit 100
fi
if [ $sim = 1 ]; then
  echo "Inst qa-plain [1] (2 local [amd64])"
  echo "Conf qa-plain (2 local [amd64])"
  echo "Inst qa-k [1] (2 local [amd64])"
  echo "Conf qa-k (2 local [amd64])"
  echo "2 upgraded, 0 newly installed, 0 to remove and 0 not upgraded."
  exit 0
fi
echo "2 upgraded, 0 newly installed, 0 to remove and 0 not upgraded."
exit 0
)SH";

int main(int argc, char** argv)
{
  if (argc < 2) {
    std::fprintf(stderr, "usage: test-r16 HELPER\n");
    return 2;
  }
  const char* helper = argv[1];

  /* L2-2 */
  expect(deb_versions_match("0:2.0-1", "2.0-1"), "L2-2: 0:2.0-1 matches 2.0-1");
  expect(deb_versions_match("2.0-1", "0:2.0-1"), "L2-2: 2.0-1 matches 0:2.0-1");
  expect(deb_versions_match("0:2.0-1", "0:2.0-1"), "L2-2: 0:2.0-1 matches itself");
  expect(deb_versions_match("00:2.0-1", "2.0-1"), "L2-2: a zero epoch written 00: matches no epoch");
  expect(deb_versions_match("0%3a2.0-1", "2.0-1"), "L2-2: a filename-encoded zero epoch matches no epoch");
  expect(!deb_versions_match("1:2.0-1", "2.0-1"), "L2-2: 1:2.0-1 does not match 2.0-1");
  expect(!deb_versions_match("2.0-1", "1:2.0-1"), "L2-2: 2.0-1 does not match 1:2.0-1");
  expect(!deb_versions_match("1:2.0-1", "0:2.0-1"), "L2-2: 1:2.0-1 does not match 0:2.0-1");
  expect(deb_versions_match("1:2.0-1", "1%3a2.0-1"), "L2-2: a non-zero epoch still matches its filename encoding");
  expect(!deb_versions_match("0:2.0-1", "2.0-2"), "L2-2: different revisions still differ");
  expect(canonical_deb_version("0:2.0-1") == "2.0-1", "L2-2: canonical 0:2.0-1 is 2.0-1");
  expect(canonical_deb_version("1:2.0-1") == "1:2.0-1", "L2-2: canonical keeps a non-zero epoch");

  /* M2-2 */
  const std::string fetch =
      "E: Failed to fetch http://deb.devuan.org/merged/dists/excalibur/InRelease  Could not connect to "
      "deb.devuan.org:80 (0.0.0.0). - connect (111: Connection refused)";
  const std::string shown = friendly_job_error(fetch, JobKind::Check);
  expect(!has_codename(shown), "M2-2: a failed fetch of dists/excalibur/InRelease is shown without the codename");
  expect(has(shown, "Failed to fetch http://deb.devuan.org/merged/dists/release/InRelease") &&
             has(shown, "Could not connect to deb.devuan.org:80"),
         "M2-2: the scrubbed fetch error still says what failed and why");
  const std::string suites =
      "Err:8 http://ftp.fau.de/devuan/merged excalibur-backports InRelease\n"
      "Err:7 http://ftp.fau.de/devuan/merged EXCALIBUR-updates InRelease\n"
      "W: Failed to fetch http://ftp.fau.de/devuan/merged/dists/Excalibur-security/InRelease  Unable to connect\n"
      "E: The repository 'http://deb.devuan.org/merged Excalibur Release' no longer has a Release file.";
  const std::string suites_shown = friendly_job_error(suites, JobKind::Check);
  expect(!has_codename(suites_shown), "M2-2: suite variants and letter cases are scrubbed");
  expect(has(suites_shown, "merged release InRelease") && has(suites_shown, "dists/release/InRelease"),
         "M2-2: scrubbed suite names read 'release'");
  expect(scrub_codename("plain text") == "plain text", "M2-2: text without the codename is unchanged");
  SimulateResult warn;
  warn.status = SimulateResult::UpToDate;
  warn.warning = "W: Failed to fetch http://ftp.fau.de/devuan/merged/dists/excalibur-security/InRelease  Unable to connect to ftp.fau.de:http:";
  expect(!has_codename(outcome_check(warn, 0, false).status), "M2-2: a partial-fetch warning is scrubbed");
  SimulateResult err;
  err.status = SimulateResult::Error;
  err.error_msg = fetch;
  expect(!has_codename(outcome_check(err, 100, false).status), "M2-2: a check error is scrubbed");
  expect(!has_codename(outcome_install(err, 100, true).status), "M2-2: an install error is scrubbed");

  /* L2-1 */
  const std::string apt_out =
      "Reading package lists...\nBuilding dependency tree...\nThe following packages will be REMOVED:\n"
      "  qa-old\nE: Packages need to be removed but remove is disabled.\n";
  const std::string plain = no_remove_message(apt_out);
  expect(has(plain, "The update was stopped because installing it would require removing another package (qa-old).") &&
             has(plain, "Nothing was installed or removed.") && has(plain, "Check for updates again") &&
             !has(plain, "remove is disabled"),
         "L2-1: the plain message names the package apt would remove and says what to do");
  const std::string bare = friendly_job_error("E: Packages need to be removed but remove is disabled.", JobKind::Install);
  expect(has(bare, "The update was stopped because installing it would require removing another package.") &&
             !has(bare, "remove is disabled"),
         "L2-1: the bare apt line is shown in plain language");
  const std::string multi = no_remove_message("The following packages will be REMOVED:\n  qa-old qa-two\n  qa-three\n"
                                              "0 upgraded, 0 newly installed, 3 to remove and 0 not upgraded.\n"
                                              "E: Packages need to be removed but remove is disabled.\n");
  expect(has(multi, "removing other packages (qa-old, qa-two, qa-three)"), "L2-1: several removed packages are all named");

  /* Helper end to end with a fake apt-get. */
  char tmpl[] = "/tmp/lcos-r16-XXXXXX";
  if (mkdtemp(tmpl) == nullptr) {
    expect(false, "mkdtemp");
    return 1;
  }
  lcos_test::cleanup_at_exit(tmpl);
  const std::string dir = tmpl;
  const std::string debconf = dir + "/debconf";
  const std::string state = dir + "/state";
  for (const auto& d : {dir + "/updates", dir + "/lists", state, debconf})
    mkdir(d.c_str(), 0755);
  write_file(dir + "/apt-get", kStubApt, 0755);
  write_file(dir + "/apt-cache", "#!/bin/sh\nexit 0\n", 0755);
  write_file(dir + "/dpkg-deb", "#!/bin/sh\nexit 2\n", 0755);
  write_file(dir + "/dpkg", "#!/bin/sh\nexit 0\n", 0755);
  write_file(debconf + "/templates.dat", "");
  write_file(debconf + "/config.dat", "");
  write_file(dir + "/status",
             "Package: qa-plain\nStatus: install ok installed\nVersion: 1\n\n"
             "Package: qa-k\nStatus: install ok installed\nVersion: 1\n\n"
             "Package: qa-old\nStatus: install ok installed\nVersion: 1\n\n");
  auto env_for = [&](const char* which) {
    write_file(dir + "/case", which);
    return std::vector<std::pair<std::string, std::string>>{
        {"LCOS_UPDATES_APT_GET", dir + "/apt-get"},
        {"LCOS_UPDATES_APT_CACHE", dir + "/apt-cache"},
        {"LCOS_UPDATES_DPKG_DEB", dir + "/dpkg-deb"},
        {"LCOS_UPDATES_DPKG", dir + "/dpkg"},
        {"LCOS_UPDATES_DPKG_STATUS", dir + "/status"},
        {"LCOS_UPDATES_DPKG_UPDATES_DIR", dir + "/updates"},
        {"LCOS_UPDATES_LISTS_DIR", dir + "/lists"},
        {"LCOS_UPDATES_STATE_DIR", state},
        {"LCOS_UPDATES_DEBCONF_DIR", debconf},
        {"LCOS_UPDATES_REBOOT_FILE", dir + "/reboot-required"},
        {"LCOS_STUB_CASE", which}};
  };
  {
    const HelperRun r = run_helper(helper, {"upgrade", "qa-plain=2", "qa-k=2"}, env_for("no-remove"));
    const SimulateResult p = parse_protocol(r.out);
    const std::string ui = outcome_install(p, r.status, true).status;
    expect(r.status != 0 && p.status == SimulateResult::Error, "L2-1: the helper reports the --no-remove abort as an error");
    expect(has(p.error_msg, "removing another package (qa-old)") && !has(p.error_msg, "remove is disabled"),
           "L2-1: the helper emits the plain-language message with the removed package name");
    expect(has(ui, "removing another package (qa-old)") && !has(ui, "remove is disabled"),
           "L2-1: the window shows the plain-language message");
  }
  {
    const HelperRun r = run_helper(helper, {"upgrade", "qa-plain=2", "qa-k=2"}, env_for("no-remove-bare"));
    const SimulateResult p = parse_protocol(r.out);
    expect(p.status == SimulateResult::Error && has(p.error_msg, "The update was stopped because") &&
               !has(p.error_msg, "remove is disabled"),
           "L2-1: without a REMOVED list the helper still emits the plain-language message");
  }

  if (g_fails != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all round 2 regression tests passed\n");
  return 0;
}
