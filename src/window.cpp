/* lcos-updates — GTK3 window (never runs as root).
 * Copyright (C) 2026 LCOS
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "window.hpp"

#include "timeouts.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <fcntl.h>
#include <gio/gio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
const char kHelperPath[] = "/usr/libexec/lcos-updates-helper";
const char kPkexecPath[] = "/usr/bin/pkexec";
/* 120s update + 120s simulate + slack. Install also re-simulates.
 * Restarted when the helper announces HELPER_READY, so polkit time does not
 * eat the budget. Restarted again when a configuring dpkg exits. */
const int kCheckTimeoutMs = kCheckTimeoutSec * 1000;
const int kInstallTimeoutMs = kInstallTimeoutSec * 1000;
const int kAuthTimeoutMs = kAuthTimeoutSec * 1000;
const int kPulseIntervalMs = 100;

/* Round 11 (U-1, U-5): dpkg's status database is world-readable, so the
 * window reads it without a password. */
const char* dpkg_status_file()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_TEST_DPKG_STATUS");
  if (env != nullptr && env[0] == '/')
    return env;
#endif
  return "/var/lib/dpkg/status";
}

std::string read_status_file()
{
  std::string text;
  try {
    text = Glib::file_get_contents(dpkg_status_file());
  } catch (const Glib::Error&) {
    text.clear();
  }
  return text;
}

/* 0.9.5-2: lcos-base's dpkg trigger writes this marker (and .pkgs) after a
 * kernel, firmware or microcode install. It is world-readable, so the window
 * reads it without a password. Only the test build can point elsewhere. */
const char* reboot_marker_path()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_TEST_REBOOT_FILE");
  if (env != nullptr && env[0] == '/')
    return env;
#endif
  return "/var/run/reboot-required";
}

std::string read_small_file(const std::string& path, std::size_t cap)
{
  std::string text;
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return text;
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return text;
  }
  char buf[4096];
  while (text.size() < cap) {
    const ssize_t n = ::read(fd, buf, std::min(sizeof buf, cap - text.size()));
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    text.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  return text;
}

RebootMarker read_reboot_marker()
{
  RebootMarker marker;
  const std::string path = reboot_marker_path();
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0)
    return marker;
  marker.present = true;
  marker.pkgs = parse_reboot_marker_pkgs(read_small_file(path + ".pkgs", 64 * 1024));
  return marker;
}

const char* pkexec_path()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_TEST_PKEXEC");
  if (env != nullptr && env[0] == '/')
    return env;
#else
  (void)0;
#endif
  return kPkexecPath;
}

/* elogind provides loginctl. The session's own polkit action authorizes it.
 * This is not a root helper, and a failure is reported here. */
const char* loginctl_path()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_TEST_LOGINCTL");
  if (env != nullptr && env[0] == '/')
    return env;
#else
  (void)0;
#endif
  return "/usr/bin/loginctl";
}

int gui_timeout_ms(int fallback)
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_GUI_TIMEOUT_MS");
  if (env != nullptr && env[0] != '\0') {
    char* end = nullptr;
    const long parsed = std::strtol(env, &end, 10);
    if (end != env && *end == '\0' && parsed >= 200 && parsed <= 600000)
      return static_cast<int>(parsed);
  }
#else
  (void)fallback;
#endif
  return fallback;
}

std::string strip_helper_marker(std::string err, const char* tag)
{
  const std::string needle = tag;
  for (;;) {
    const std::string::size_type pos = err.find(needle);
    if (pos == std::string::npos)
      break;
    err.erase(pos, needle.size());
  }
  return err;
}

std::string strip_helper_markers(std::string err)
{
  err = strip_helper_marker(std::move(err), "HELPER_READY\n");
  err = strip_helper_marker(std::move(err), "DPKG_STARTED\n");
  return strip_helper_marker(std::move(err), "DPKG_IDLE\n");
}

struct InhibitHold {
  int logind_fd = -1;
  guint cookie = 0;
};

int stall_notice_sec()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_STALL_NOTICE_SEC");
  if (env != nullptr && env[0] != '\0') {
    char* end = nullptr;
    const long parsed = std::strtol(env, &end, 10);
    if (end != env && *end == '\0' && parsed >= 1 && parsed <= kStallNoticeSec)
      return static_cast<int>(parsed);
  }
#else
  (void)0;
#endif
  return kStallNoticeSec;
}

int stall_inhibit_sec()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_STALL_INHIBIT_SEC");
  if (env != nullptr && env[0] != '\0') {
    char* end = nullptr;
    const long parsed = std::strtol(env, &end, 10);
    if (end != env && *end == '\0' && parsed >= 1 && parsed <= kStallInhibitSec)
      return static_cast<int>(parsed);
  }
#else
  (void)0;
#endif
  const int notice = stall_notice_sec();
  return kStallInhibitSec < notice ? notice : kStallInhibitSec;
}

bool fake_inhibit()
{
#ifdef LCOS_UPDATES_TEST
  const char* env = std::getenv("LCOS_UPDATES_FAKE_INHIBIT");
  return env != nullptr && env[0] == '1' && env[1] == '\0';
#else
  return false;
#endif
}

/* elogind Inhibit. mode is "block" or "delay". Returns a held fd, or -1. */
int take_logind(const Glib::ustring& reason, const char* mode)
{
  if (fake_inhibit()) {
    int pipes[2] = {-1, -1};
    if (pipe(pipes) != 0)
      return -1;
    ::close(pipes[1]);
    return pipes[0];
  }
  int fd = -1;
  try {
    auto conn = Gio::DBus::Connection::get_sync(Gio::DBus::BUS_TYPE_SYSTEM);
    auto proxy = Gio::DBus::Proxy::create_sync(conn, "org.freedesktop.login1",
                                               "/org/freedesktop/login1",
                                               "org.freedesktop.login1.Manager");
    GError* error = nullptr;
    GUnixFDList* out_fds = nullptr;
    GVariant* result = g_dbus_proxy_call_with_unix_fd_list_sync(
        G_DBUS_PROXY(proxy->gobj()), "Inhibit",
        g_variant_new("(ssss)", "shutdown:sleep", "LCOS Updates", reason.c_str(), mode),
        G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &out_fds, nullptr, &error);
    if (error != nullptr) {
      g_error_free(error);
    } else if (result != nullptr && out_fds != nullptr) {
      gint32 index = -1;
      g_variant_get(result, "(h)", &index);
      if (index >= 0)
        fd = g_unix_fd_list_get(out_fds, index, nullptr);
    }
    if (result != nullptr)
      g_variant_unref(result);
    if (out_fds != nullptr)
      g_object_unref(out_fds);
  } catch (const Glib::Error&) {
  }
  return fd;
}

/* elogind's login1 block inhibitor, plus Gtk's session inhibit. Either may
 * fail; the caller shows a logout warning when both do. */
InhibitHold take_inhibitors(Gtk::Application* app, Gtk::Window& window, const Glib::ustring& reason)
{
  InhibitHold hold;
  hold.logind_fd = take_logind(reason, "block");
  if (fake_inhibit())
    return hold;
  if (app != nullptr) {
    try {
      hold.cookie = app->inhibit(window, Gtk::APPLICATION_INHIBIT_LOGOUT | Gtk::APPLICATION_INHIBIT_SUSPEND,
                                 reason);
    } catch (const Glib::Error&) {
      hold.cookie = 0;
    }
  }
  return hold;
}

bool apt_plan_line(const Glib::ustring& line)
{
  return line.compare(0, 5, "Inst ") == 0 || line.compare(0, 5, "Conf ") == 0;
}

bool progress_has_count(const Glib::ustring& line)
{
  return line.find('(') != Glib::ustring::npos && line.find(" of ") != Glib::ustring::npos;
}

Glib::ustring package_being_configured(const Glib::ustring& line)
{
  if (!progress_is_configure_line(std::string(line)))
    return {};
  return progress_package_name(std::string(line));
}

std::string read_fd_text(int fd)
{
  if (fd < 0)
    return {};
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  std::string out;
  char buf[512];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof buf);
    if (n > 0) {
      out.append(buf, static_cast<std::size_t>(n));
      if (out.size() > 2000) {
        out.resize(2000);
        break;
      }
      continue;
    }
    break;
  }
  std::string reason;
  for (char ch : out) {
    if (ch == '\r' || ch == '\n' || ch == '\t')
      reason.push_back(' ');
    else
      reason.push_back(ch);
  }
  std::size_t begin = 0;
  while (begin < reason.size() && reason[begin] == ' ')
    ++begin;
  std::size_t end = reason.size();
  while (end > begin && reason[end - 1] == ' ')
    --end;
  reason = reason.substr(begin, end - begin);
  if (reason.size() > 180)
    reason.resize(180);
  return reason;
}

std::string restart_failure_text(const std::string& reason)
{
  if (reason.empty())
    return "Could not restart this computer.";
  return "Could not restart this computer. " + reason;
}

std::string authentication_message(const std::string& err, int exit_code)
{
  const Glib::ustring lower = Glib::ustring(err).lowercase();
  const std::string text(lower);
  auto has = [&](const char* needle) { return text.find(needle) != std::string::npos; };
  if (has("no authentication agent") || has("authentication agent found"))
    return "No authentication agent is running. Start xfce-polkit or lxpolkit, then try again.";
  if (has("not authorized") || has("not authorised"))
    return "The password was not accepted, or this account cannot administer this computer.";
  if (has("dismiss"))
    return "Authentication was cancelled.";
  if ((exit_code == 127 || exit_code == 126) && err.find_first_not_of(" \t\r\n") == std::string::npos)
    return "Could not run the update helper (pkexec).";
  return {};
}
}

/* 0.9.7-2: one window width for every state (wider only for the button row). */
static constexpr int kWindowWidth = 560;

UpdatesWindow::UpdatesWindow(bool check_on_start)
{
  set_title("Check for updates…");
  /* Width only: height follows natural request so the pre-check window hugs
   * status + buttons (no blank strip under a taller default). */
  set_default_size(kWindowWidth, -1);
  /* 0.9.7-2: 560 is also the minimum width. GTK gives the window manager a
   * minimum height measured at the minimum width, so a narrower minimum let
   * wrapped text (the commit note) hold the window taller than its content. */
  m_vbox.set_size_request(kWindowWidth, -1);
  m_vbox.signal_size_allocate().connect([this](Gtk::Allocation& a) {
    if (a.get_width() == m_requested_width)
      m_pending_width = m_requested_width;
  });
  set_border_width(0);
  /* Window-manager chrome only: do not call set_titlebar / HeaderBar. */
  /* Reinforce default icon for WMs that ignore gtk_window_set_default_icon_name. */
  set_icon_name(lcos_updates::kIconName);

  auto* file_menu = Gtk::manage(new Gtk::Menu());
  auto* quit_item = Gtk::manage(new Gtk::MenuItem("_Quit", true));
  quit_item->signal_activate().connect(sigc::mem_fun(*this, &UpdatesWindow::on_quit));
  file_menu->append(*quit_item);
  auto* file_item = Gtk::manage(new Gtk::MenuItem("_File", true));
  file_item->set_submenu(*file_menu);
  m_menubar.append(*file_item);

  auto* help_menu = Gtk::manage(new Gtk::Menu());
  auto* about_item = Gtk::manage(new Gtk::MenuItem("_About…", true));
  about_item->signal_activate().connect(sigc::mem_fun(*this, &UpdatesWindow::on_about));
  help_menu->append(*about_item);
  auto* help_item = Gtk::manage(new Gtk::MenuItem("_Help", true));
  help_item->set_submenu(*help_menu);
  m_menubar.append(*help_item);
  m_menubar.show_all();

  m_status.set_line_wrap(true);
  m_status.set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
  m_status.set_max_width_chars(64);
  /* Selectable so a long error can be copied, but not focusable: a focused
   * selectable label opens with its whole sentence highlighted. */
  m_status.set_selectable(true);
  m_status.set_can_focus(false);
  m_status.set_xalign(0.0f);
  m_status.set_yalign(0.0f);
  set_status_text("Check for updates.");
  m_status.select_region(0, 0);

  /* A long apt error wraps inside the window and scrolls instead of pushing
   * the buttons off the screen. */
  /* EXTERNAL (no scrollbar) until the text is taller than the cap: an
   * AUTOMATIC vertical scrollbar raises the minimum height to ~46px, which
   * left a blank band under a one-line status. */
  m_status_scroll.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_EXTERNAL);
  m_status_scroll.set_shadow_type(Gtk::SHADOW_NONE);
  m_status_scroll.set_propagate_natural_height(true);
  m_status_scroll.add(m_status);
  m_status_scroll.signal_size_allocate().connect([this](Gtk::Allocation& allocation) {
    const int width = allocation.get_width() > 80 ? allocation.get_width() : 80;
    /* 0.9.7-2 (UL-7): measure the wrapped text at the full width and cap it
     * at 8 whole lines; a cut-off half line read as broken text. */
    auto layout = m_status.create_pango_layout(m_status.get_text());
    layout->set_width(width * PANGO_SCALE);
    layout->set_wrap(Pango::WRAP_WORD_CHAR);
    int text_w = 0;
    int text_h = 0;
    layout->get_pixel_size(text_w, text_h);
    const int cap = status_cap();
    const bool scroll = text_h > cap;
    if (scroll) {
      int req_w = 0;
      int req_h = 0;
      m_status.get_size_request(req_w, req_h);
      if (req_w != -1)
        m_status.set_size_request(-1, -1);
    } else if (m_status.get_allocated_width() != width) {
      m_status.set_size_request(width, -1);
    }
    const Gtk::PolicyType want = scroll ? Gtk::POLICY_AUTOMATIC : Gtk::POLICY_EXTERNAL;
    Gtk::PolicyType hpol;
    Gtk::PolicyType vpol;
    m_status_scroll.get_policy(hpol, vpol);
    /* GtkScrolledWindow does not do height-for-width, so pin the content
     * height to the wrapped text at the real width: no blank lines under a
     * status that wrapped at the narrower natural width. A scrolling status
     * shows 8 whole lines under a 6px top inset; the bottom inset scrolls
     * with the text, so it does not show part of a ninth line. */
    const int want_h = scroll ? cap + 6 : (text_h > 0 ? text_h : 1);
    if (vpol != want || m_status_scroll.get_min_content_height() != want_h) {
      m_status_policy = want;
      m_status_height = want_h;
      /* Trackable slot: dropped automatically if the window goes away first. */
      Glib::signal_idle().connect_once(sigc::mem_fun(*this, &UpdatesWindow::apply_status_height));
    } else {
      /* Same height as before: nothing to refit for this text. */
      m_status_changed = false;
    }
  });

  m_commit_note.set_line_wrap(true);
  m_commit_note.set_xalign(0.0f);
  m_commit_note.set_max_width_chars(64);
  m_commit_note.set_no_show_all(true);
  m_commit_note.set_text("This install will finish on its own.");
  m_commit_note.hide();

  m_warning.set_line_wrap(true);
  m_warning.set_xalign(0.0f);
  m_warning.set_max_width_chars(64);
  m_warning.set_no_show_all(true);
  m_warning.hide();

  /* 0.9.5-4: the restart-marker notice, outside the scrolling status.
   * 0.9.7-2 (UL-12): a 12px group gap separates it from the status. */
  m_restart_note.set_line_wrap(true);
  m_restart_note.set_margin_bottom(6);
  m_restart_note.set_xalign(0.0f);
  m_restart_note.set_max_width_chars(64);
  m_restart_note.set_no_show_all(true);
  m_restart_note.hide();

  /* 0.9.7-2 (UL-3): the spinner sits at the start of the button row, not
   * beside the status, so the text does not jump 24px when a job starts. */
  m_spinner.set_no_show_all(true);
  m_spinner.set_size_request(18, 18);
  m_spinner.set_valign(Gtk::ALIGN_CENTER);
  m_status_row.pack_start(m_status_scroll, Gtk::PACK_EXPAND_WIDGET, 0);

  m_progress.set_no_show_all(true);
  /* 0.9.7-2 (UL-4): the text line is always there (empty while pulsing), so
   * the bar keeps one height when the first percent arrives. */
  m_progress.set_show_text(true);
  m_progress.set_text("");
  m_progress.set_pulse_step(0.05);
  m_progress.hide();

  m_store = Gtk::ListStore::create(m_cols);
  m_view.set_model(m_store);
  m_view.append_column("Package", m_cols.package);
  m_view.append_column("Old version", m_cols.old_version);
  m_view.append_column("New version", m_cols.new_version);
  m_view.append_column("Size", m_cols.size);
  m_view.append_column("Security", m_cols.security);
  m_view.set_headers_visible(true);
  m_view.get_selection()->set_mode(Gtk::SELECTION_NONE);
  /* Fixed shares keep the versions and the size inside the window. Long
   * package names ellipsize instead of pushing the new version off screen. */
  /* 0.9.7-2 (UL-1): the five columns fit the 534px list of a 560px window. */
  tune_column(0, 128, true, Pango::ELLIPSIZE_END, false);
  tune_column(1, 108, false, Pango::ELLIPSIZE_MIDDLE, true);
  tune_column(2, 140, false, Pango::ELLIPSIZE_MIDDLE, true);
  tune_column(3, 72, false, Pango::ELLIPSIZE_NONE, false);
  tune_column(4, 72, false, Pango::ELLIPSIZE_NONE, false);
  m_view.set_has_tooltip(true);
  m_view.signal_query_tooltip().connect(sigc::mem_fun(*this, &UpdatesWindow::on_view_tooltip));

  m_scroller.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
  m_scroller.set_shadow_type(Gtk::SHADOW_IN);
  /* Size the list to its rows (up to a cap set in show_package_list) instead
   * of opening a near-full-screen window around three rows. */
  /* 0.9.7-2 (UL-8): 72 = header + two rows, only for a small window. */
  m_scroller.set_min_content_height(72);
  m_scroller.set_propagate_natural_height(true);
  m_scroller.set_max_content_height(420);
  m_scroller.set_no_show_all(true);
  m_scroller.add(m_view);
  m_scroller.hide();

  m_new_heading.set_text("New packages");
  m_new_heading.set_halign(Gtk::ALIGN_START);
  /* 0.9.7-2 (UL-9): 12px group gap above the heading, 6px to its list. */
  m_new_heading.set_margin_top(6);
  m_new_heading.set_no_show_all(true);
  m_new_heading.hide();
  m_new_store = Gtk::ListStore::create(m_new_cols);
  m_new_view.set_model(m_new_store);
  m_new_view.append_column("Package", m_new_cols.package);
  m_new_view.append_column("Version", m_new_cols.version);
  m_new_view.append_column("Size", m_new_cols.size);
  m_new_view.set_headers_visible(true);
  m_new_view.get_selection()->set_mode(Gtk::SELECTION_NONE);
  /* 0.9.7-2 (UL-10): Version and Size line up under New version and Size. */
  tune_column(m_new_view, 0, 236, false, Pango::ELLIPSIZE_END, false);
  tune_column(m_new_view, 1, 140, false, Pango::ELLIPSIZE_MIDDLE, false);
  tune_column(m_new_view, 2, 72, false, Pango::ELLIPSIZE_NONE, false);
  for (int i = 0; i < 3; ++i)
    if (Gtk::TreeViewColumn* column = m_view.get_column(i))
      column->property_width().signal_changed().connect(sigc::mem_fun(*this, &UpdatesWindow::sync_new_columns));
  m_new_scroller.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
  m_new_scroller.set_shadow_type(Gtk::SHADOW_IN);
  /* Show every new package (the old fixed 72px clipped the list to two). */
  m_new_scroller.set_propagate_natural_height(true);
  m_new_scroller.set_max_content_height(160);
  m_new_scroller.set_no_show_all(true);
  m_new_scroller.add(m_new_view);
  m_new_scroller.hide();

  m_buttons.set_layout(Gtk::BUTTONBOX_END);
  /* 0.9.7-2 (UL-2, UL-11): buttons take their own width (at least 96px)
   * with 6px between them, instead of all growing to the widest. */
  m_buttons.set_spacing(6);
  m_buttons.set_homogeneous(false);
  for (Gtk::Button* button : {&m_cancel, &m_install, &m_check, &m_restart, &m_repair, &m_cleanup})
    button->set_size_request(96, -1);
  m_install.set_sensitive(false);
  m_install.set_can_default(true);
  m_check.set_can_default(true);
  m_cancel.set_sensitive(false);
  m_cancel.set_can_default(true);
  m_restart.set_no_show_all(true);
  m_restart.set_sensitive(false);
  m_restart.hide();
  m_restart.set_can_default(true);
  m_buttons.pack_start(m_cancel, Gtk::PACK_SHRINK);
  m_buttons.pack_start(m_install, Gtk::PACK_SHRINK);
  m_buttons.pack_start(m_check, Gtk::PACK_SHRINK);
  m_buttons.pack_start(m_restart, Gtk::PACK_SHRINK);
  /* Round 10 (U-1): shown only when a check or install says dpkg was left
   * interrupted or with broken dependencies. */
  m_repair.set_no_show_all(true);
  m_repair.set_can_default(true);
  m_repair.set_tooltip_text("Finish the interrupted install and fix missing dependencies. "
                            "Nothing is removed.");
  m_repair.hide();
  m_buttons.pack_start(m_repair, Gtk::PACK_SHRINK);
  m_cleanup.set_no_show_all(true);
  m_cleanup.set_tooltip_text("Remove packages that were installed as dependencies and are no longer needed.");
  m_cleanup.hide();
  m_buttons.pack_start(m_cleanup, Gtk::PACK_SHRINK);
  for (Gtk::Button* button : {&m_cancel, &m_install, &m_check, &m_restart, &m_repair, &m_cleanup})
    m_buttons.set_child_non_homogeneous(*button, true);
  m_cleanup.signal_clicked().connect(sigc::mem_fun(*this, &UpdatesWindow::on_cleanup_clicked));
  apply_button_order();
  m_check.signal_clicked().connect(sigc::mem_fun(*this, &UpdatesWindow::on_check_clicked));
  m_install.signal_clicked().connect(sigc::mem_fun(*this, &UpdatesWindow::on_install_clicked));
  m_cancel.signal_clicked().connect(sigc::mem_fun(*this, &UpdatesWindow::on_cancel_clicked));
  m_restart.signal_clicked().connect(sigc::mem_fun(*this, &UpdatesWindow::on_restart_clicked));
  m_repair.signal_clicked().connect(sigc::mem_fun(*this, &UpdatesWindow::on_repair_clicked));

  m_content.set_border_width(12);
  m_content.pack_start(m_restart_note, Gtk::PACK_SHRINK);
  m_content.pack_start(m_status_row, Gtk::PACK_SHRINK);
  m_content.pack_start(m_commit_note, Gtk::PACK_SHRINK);
  m_content.pack_start(m_warning, Gtk::PACK_SHRINK);
  m_content.pack_start(m_progress, Gtk::PACK_SHRINK);
  m_content.pack_start(m_scroller, Gtk::PACK_EXPAND_WIDGET);
  m_content.pack_start(m_new_heading, Gtk::PACK_SHRINK);
  m_content.pack_start(m_new_scroller, Gtk::PACK_SHRINK);
  /* 0.9.7-2 (UL-5, UL-9): the button row is packed at the end with a 12px
   * group gap, so an enlarged window keeps it on the bottom edge. */
  m_action_row.pack_start(m_spinner, Gtk::PACK_SHRINK);
  m_action_row.pack_end(m_buttons, Gtk::PACK_EXPAND_WIDGET);
  m_action_row.set_margin_top(6);
  m_content.pack_end(m_action_row, Gtk::PACK_SHRINK);

  m_vbox.pack_start(m_menubar, Gtk::PACK_SHRINK);
  m_vbox.pack_start(m_content, Gtk::PACK_EXPAND_WIDGET);
  add(m_vbox);
  show_all_children();
  /* Refit whenever an optional row comes or goes. */
  for (Gtk::Widget* w : std::initializer_list<Gtk::Widget*>{&m_progress, &m_warning, &m_commit_note, &m_restart_note,
                                                           &m_new_scroller, &m_restart, &m_repair, &m_cleanup}) {
    w->signal_show().connect(sigc::mem_fun(*this, &UpdatesWindow::queue_fit));
    w->signal_hide().connect(sigc::mem_fun(*this, &UpdatesWindow::queue_fit));
  }
  m_check.grab_default();
  set_default(m_check);
  signal_map().connect([this]() {
    m_status.select_region(0, 0);
    /* Round 11: an unfinished install found at startup focuses Repair. */
    if (m_job == Job::None && m_repair.get_visible() && m_repair.get_sensitive())
      m_repair.grab_focus();
    else if (m_job == Job::None && m_check.get_sensitive())
      m_check.grab_focus();
  });

  /* Round 11 (U-1): an interrupted or failed install is shown as soon as the
   * window opens, with Repair, before any password is asked. A Check that
   * runs now reports the same state from the helper. */
  {
    const std::vector<std::string> unfinished = unfinished_packages(read_status_file());
    if (!unfinished.empty()) {
      SimulateResult broken;
      broken.status = SimulateResult::Error;
      broken.error_msg = unfinished_message(unfinished, false);
      set_idle_status(broken.error_msg);
      offer_repair_for(broken);
    }
  }

  /* 0.9.5-2: a restart the system is waiting for is shown as soon as the
   * window opens, before any check or password. */
  {
    offer_restart_for_marker();
  }

  if (check_on_start)
    request_check();
}

UpdatesWindow::~UpdatesWindow()
{
  m_leave_idle.disconnect();
  m_phase_timer.disconnect();
  m_check_idle.disconnect();
  m_check_queued = false;
  m_retry.disconnect();
  ++m_spawn_gen;
  m_timeout.disconnect();
  m_pulse.disconnect();
  release_inhibitors();
  if (m_app_held) {
    if (auto app = get_application())
      app->release();
    m_app_held = false;
  }
  if (m_close_dialog != nullptr) {
    Gtk::MessageDialog* dialog = m_close_dialog;
    m_close_dialog = nullptr;
    delete dialog;
  }
  if (m_cleanup_dialog != nullptr) {
    Gtk::MessageDialog* dialog = m_cleanup_dialog;
    m_cleanup_dialog = nullptr;
    delete dialog;
  }
  if (m_restart_dialog != nullptr) {
    Gtk::MessageDialog* dialog = m_restart_dialog;
    m_restart_dialog = nullptr;
    delete dialog;
  }
  if (m_new_dialog != nullptr) {
    Gtk::MessageDialog* dialog = m_new_dialog;
    m_new_dialog = nullptr;
    delete dialog;
  }
  m_reboot_watch.disconnect();
  if (m_reboot_err_fd >= 0) {
    ::close(m_reboot_err_fd);
    m_reboot_err_fd = -1;
  }
  /* Once dpkg has started, closing the window must not cancel the install.
   * The helper ignores EOF and SIGTERM for the rest of that apt run. */
  if (m_leave_helper_running || m_install_committed || m_dpkg_started) {
    release_job_io();
    if (m_cancel_fd >= 0) {
      ::close(m_cancel_fd);
      m_cancel_fd = -1;
    }
    m_have_pid = false;
    m_pid = 0;
    m_job = Job::None;
    return;
  }
  if (m_cancel_fd >= 0) {
    ::close(m_cancel_fd);
    m_cancel_fd = -1;
  }
  /* pkexec is still this user during the password dialog. Signal that one
   * pid. After HELPER_READY the child is root; the closed pipe is the cancel. */
  if (m_have_pid && !m_helper_ready) {
    const pid_t child = static_cast<pid_t>(m_pid);
    if (child > 1)
      ::kill(child, SIGTERM);
  }
  release_job_io();
  m_have_pid = false;
  m_pid = 0;
  m_job = Job::None;
}

void UpdatesWindow::request_check()
{
  if (m_closing)
    return;
  if (m_job != Job::None || m_have_pid) {
    m_check_after_job = true;
    return;
  }
  if (m_check_queued)
    return;
  m_check_queued = true;
  m_check_idle.disconnect();
  m_check_idle = Glib::signal_idle().connect(sigc::mem_fun(*this, &UpdatesWindow::on_check_idle));
}

bool UpdatesWindow::on_check_idle()
{
  m_check_queued = false;
  if (m_closing)
    return false;
  on_check_clicked();
  return false;
}

void UpdatesWindow::set_status_text(const Glib::ustring& status)
{
  /* Round 2 QA (M2-2): every status line passes here, so the suite codename
   * from apt output can never reach the window or its notifications. */
  m_status.set_text(scrub_codename(std::string(status)));
  m_status.select_region(0, 0);
  /* 0.9.7-2 (UL-6): refit only if the new text wraps to a different height
   * (apply_status_height); a rewrap from a user resize does not refit. */
  m_status_changed = true;
  m_status.queue_resize();
  queue_content_check();
}

void UpdatesWindow::queue_content_check()
{
  if (m_content_check_queued)
    return;
  m_content_check_queued = true;
  Glib::signal_idle().connect_once(sigc::mem_fun(*this, &UpdatesWindow::check_content_height));
}

void UpdatesWindow::check_content_height()
{
  m_content_check_queued = false;
  if (!get_realized() || is_maximized() || m_fit_nat_h <= 0)
    return;
  int min_h = 0;
  int nat_h = 0;
  get_preferred_height_for_width(m_requested_width > 0 ? m_requested_width : get_allocated_width(), min_h, nat_h);
  if (nat_h > 0 && nat_h != m_fit_nat_h)
    fit_height();
}

void UpdatesWindow::queue_fit()
{
  if (m_fit_queued)
    return;
  m_fit_queued = true;
  Glib::signal_idle().connect_once(sigc::mem_fun(*this, &UpdatesWindow::run_queued_fit));
}

void UpdatesWindow::run_queued_fit()
{
  m_fit_queued = false;
  fit_height();
}

void UpdatesWindow::apply_status_height()
{
  if (m_status_height < 0)
    return;
  const bool scroll = m_status_policy == Gtk::POLICY_AUTOMATIC;
  m_status_scroll.set_shadow_type(scroll ? Gtk::SHADOW_IN : Gtk::SHADOW_NONE);
  m_status_scroll.set_overlay_scrolling(!scroll);
  const int inset = scroll ? 6 : 0;
  m_status.set_margin_start(inset);
  m_status.set_margin_end(inset);
  m_status.set_margin_top(inset);
  m_status.set_margin_bottom(inset);
  m_status_scroll.set_policy(Gtk::POLICY_NEVER, m_status_policy);
  if (m_status_height < m_status_scroll.get_min_content_height()) {
    m_status_scroll.set_min_content_height(m_status_height);
    m_status_scroll.set_max_content_height(m_status_height);
  } else {
    m_status_scroll.set_max_content_height(m_status_height);
    m_status_scroll.set_min_content_height(m_status_height);
  }
  if (m_status_changed) {
    m_status_changed = false;
    fit_height();
  }
}

int UpdatesWindow::status_cap() const
{
  /* 8 whole lines of the status font. */
  auto layout = const_cast<Gtk::Label&>(m_status).create_pango_layout("Xg");
  int w = 0;
  int h = 0;
  layout->get_pixel_size(w, h);
  if (h < 8)
    h = 19;
  return 8 * h;
}

bool UpdatesWindow::settle_fit()
{
  m_fit_nudged = true;
  fit_height();
  m_fit_nudged = false;
  return false;
}

int UpdatesWindow::height_limit() const
{
  /* Round 2 QA (M2-1): keep the whole window, title bar included, inside the
   * monitor work area. 100px covers the title bar, borders, placement, and a gap below the window. */
  int area_h = 0;
  if (get_realized()) {
    const auto display = get_display();
    const auto gdk_window = Glib::wrap(gtk_widget_get_window(const_cast<Gtk::Widget&>(static_cast<const Gtk::Widget&>(*this)).gobj()), true);
    if (display && gdk_window) {
      const auto monitor = display->get_monitor_at_window(gdk_window);
      if (monitor) {
        Gdk::Rectangle area;
        monitor->get_workarea(area);
        area_h = area.get_height();
      }
    }
  }
  if (area_h <= 200) {
    if (const auto screen = get_screen())
      area_h = screen->get_height();
  }
  if (area_h <= 200)
    return 720;
  int limit = area_h - 100;
  /* Even on a tall screen, stay at a comfortable height; the lists scroll. */
  if (limit > 720)
    limit = 720;
  if (limit < 320)
    limit = 320;
  return limit;
}

bool UpdatesWindow::fit_lists_to_screen()
{
  const int limit = height_limit();
  int min_h = 0;
  int nat_h = 0;
  const int width = m_requested_width > 0 ? m_requested_width : kWindowWidth;
  get_preferred_height_for_width(width, min_h, nat_h);
  if (nat_h <= 0)
    return false;
  const int main_max = m_scroller.get_max_content_height();
  const int new_max = m_new_scroller.get_max_content_height();
  const int main_base = m_list_cap_base > 0 ? m_list_cap_base : 420;
  constexpr int kNewBase = 160;
  constexpr int kMinList = 72;
  bool changed = false;
  if (nat_h > limit) {
    int over = nat_h - limit;
    /* Shrink the main list first, then the New packages list. Both scroll. */
    if (m_scroller.get_visible()) {
      const int have = m_scroller.get_allocated_height();
      const int room = have - kMinList;
      if (room > 0) {
        const int cut = over < room ? over : room;
        m_scroller.set_max_content_height(have - cut);
        over -= cut;
        changed = true;
      }
    }
    if (over > 0 && m_new_scroller.get_visible()) {
      const int have = m_new_scroller.get_allocated_height();
      const int room = have - kMinList;
      if (room > 0) {
        const int cut = over < room ? over : room;
        m_new_scroller.set_max_content_height(have - cut);
        over -= cut;
        changed = true;
      }
    }
    return changed;
  }
  /* Room to spare: give it back to lists that were shrunk earlier, without
   * growing past the limit. */
  int spare = limit - nat_h;
  if (spare > 4 && m_new_scroller.get_visible() && new_max < kNewBase) {
    const int want = new_max + spare < kNewBase ? new_max + spare : kNewBase;
    m_new_scroller.set_max_content_height(want);
    changed = true;
    spare = 0;
  }
  if (spare > 4 && m_scroller.get_visible() && main_max < main_base) {
    const int want = main_max + spare < main_base ? main_max + spare : main_base;
    m_scroller.set_max_content_height(want);
    changed = true;
  }
  return changed;
}

void UpdatesWindow::fit_height()
{
  /* The window hugs its content: drop height left over from a taller state
   * (progress bar, long error) so no blank band opens under the buttons, and
   * grow so the package lists are never clipped.
   * 0.9.7-2 (UL-1, UL-2): the width is 560 in every state, wider only while
   * the button row needs it, and back to 560 afterwards. It is computed
   * from the request, not read back from get_size(), which still reported
   * the old width when a resize was pending and undid it. A window the user
   * widened (or maximized) keeps its size. */
  if (!get_realized() || is_maximized())
    return;
  int min_w = 0;
  int nat_w = 0;
  get_preferred_width(min_w, nat_w);
  int target_w = min_w > kWindowWidth ? min_w : kWindowWidth;
  const int alloc_w = get_allocated_width();
  if (alloc_w > target_w && alloc_w > m_requested_width && alloc_w > m_pending_width)
    target_w = alloc_w;
  int width = 0;
  int height = 0;
  get_size(width, height);
  m_requested_width = target_w;
  /* Round 2 QA (M2-1): shrink (or restore) the scrolling lists so the
   * natural height fits the screen. A change is measured on the next fit. */
  if (fit_lists_to_screen()) {
    queue_fit();
    return;
  }
  int min_h = 0;
  int nat_h = 0;
  get_preferred_height_for_width(target_w, min_h, nat_h);
  /* Compare against the allocation: get_size() reports the last requested
   * size, which can already equal nat_h after the window grew by itself. */
  if (nat_h <= 0)
    return;
  const int limit = height_limit();
  if (nat_h > limit)
    nat_h = limit;
  if (target_w > m_pending_width)
    m_pending_width = target_w;
  m_fit_nat_h = nat_h;
  if (height != nat_h || width != target_w) {
    resize(target_w, nat_h);
  } else if (get_allocated_height() != nat_h && !m_fit_nudged) {
    /* The window grew past its request when a row appeared (the request
     * stayed nat_h), so re-requesting nat_h is a no-op. Nudge the request,
     * then settle on nat_h once that has been processed (once). */
    resize(target_w, nat_h + 1);
    Glib::signal_timeout().connect(sigc::mem_fun(*this, &UpdatesWindow::settle_fit), 50);
  }
}

void UpdatesWindow::set_busy(bool busy, const Glib::ustring& status)
{
  /* Always replace prior error/status text — never leave a stale string. */
  set_status_text(status);
  m_check.set_sensitive(!busy);
  m_cancel.set_sensitive(busy && !m_install_committed);
  if (busy)
    m_install.set_sensitive(false);
  if (busy && !m_install_committed)
    use_cancel_as_default();
  m_pulse.disconnect();
  if (busy) {
    m_repair.hide();
    m_cleanup.hide();
    m_restart.hide();
    m_restart.set_sensitive(false);
    hide_restart_note();
    m_spinner.show();
    m_spinner.start();
    /* The bar stays hidden until HELPER_READY. During the password dialog
     * it would otherwise look like packages were already moving. */
    m_progress.hide();
  } else {
    m_spinner.stop();
    m_spinner.hide();
    m_progress.set_fraction(0.0);
    m_progress.hide();
  }
}

void UpdatesWindow::set_idle_status(const Glib::ustring& status)
{
  /* Explicit success/idle path: clear any prior error and stop busy chrome. */
  set_busy(false, status);
}

bool UpdatesWindow::on_pulse_tick()
{
  if (m_job == Job::None)
    return false;
  if (m_progress_percent >= 0) {
    m_progress.set_show_text(true);
    m_progress.set_text(std::to_string(m_progress_percent) + "%");
    m_progress.set_fraction(static_cast<double>(m_progress_percent) / 100.0);
  } else {
    m_progress.set_text("");
    m_progress.pulse();
  }
  return true;
}

void UpdatesWindow::show_job_progress()
{
  if (m_job == Job::None)
    return;
  m_progress.set_fraction(0.0);
  m_progress.pulse();
  m_progress.show();
  m_pulse.disconnect();
  m_pulse = Glib::signal_timeout().connect(sigc::mem_fun(*this, &UpdatesWindow::on_pulse_tick),
                                           kPulseIntervalMs);
}

void UpdatesWindow::show_packages(const std::vector<PackageUpgrade>& packages)
{
  std::vector<PackageUpgrade> rows = packages;
  std::stable_sort(rows.begin(), rows.end(), [](const PackageUpgrade& a, const PackageUpgrade& b) {
    if (a.security != b.security)
      return a.security;
    return a.name < b.name;
  });
  m_store->clear();
  for (const auto& pkg : rows) {
    Gtk::TreeModel::Row row = *(m_store->append());
    row[m_cols.package] = pkg.name;
    row[m_cols.old_version] = pkg.old_version;
    row[m_cols.new_version] = pkg.new_version;
    row[m_cols.version_tip] = pkg.old_version + " → " + pkg.new_version;
    row[m_cols.size] = pkg.size;
    row[m_cols.security] = pkg.security ? "Yes" : "";
  }
  show_package_list();
}

void UpdatesWindow::show_new_packages(const std::vector<PackageUpgrade>& packages)
{
  std::vector<PackageUpgrade> rows = packages;
  std::stable_sort(rows.begin(), rows.end(), [](const PackageUpgrade& a, const PackageUpgrade& b) {
    return a.name < b.name;
  });
  m_new_store->clear();
  for (const auto& pkg : rows) {
    if (pkg.name.empty() || pkg.new_version.empty())
      continue;
    Gtk::TreeModel::Row row = *(m_new_store->append());
    row[m_new_cols.package] = pkg.name;
    row[m_new_cols.version] = pkg.new_version;
    row[m_new_cols.size] = pkg.size;
  }
  if (m_new_store->children().empty()) {
    m_new_heading.hide();
    m_new_scroller.hide();
    return;
  }
  m_new_view.show();
  m_new_heading.show();
  m_new_scroller.show();
}

void UpdatesWindow::show_package_list()
{
  /* Explicit show(): show_all() is a no-op while no_show_all is set on the scroller. */
  m_view.show();
  m_scroller.show();
  /* Cap the list so the window never outgrows the screen, then let the
   * window take its natural height: a short list no longer opens a tall
   * window full of empty rows. */
  int list_cap = 420;
  if (const auto screen = get_screen()) {
    const int sh = screen->get_height();
    if (sh > 200) {
      list_cap = sh - 340;
      if (list_cap > 420)
        list_cap = 420;
      if (list_cap < 120)
        list_cap = 120;
    }
  }
  m_list_cap_base = list_cap;
  m_scroller.set_max_content_height(list_cap);
  if (m_new_scroller.get_max_content_height() < 160)
    m_new_scroller.set_max_content_height(160);
  /* 0.9.7-2 (UL-1): no 780px widen; the columns fit the 560px window. */
  queue_fit();
  use_install_as_default();
}

void UpdatesWindow::hide_package_list()
{
  m_store->clear();
  m_scroller.hide();
  if (m_new_store)
    m_new_store->clear();
  m_debconf_pkgs.clear();
  m_new_heading.hide();
  m_new_scroller.hide();
  /* Collapse to the natural height of menubar + status + buttons. The fit
   * runs from idle, after every row for the new state is shown or hidden;
   * measuring here caught the progress bar mid-check and kept its height. */
  queue_fit();
  use_check_as_default();
}

void UpdatesWindow::tune_column(int index, int width, bool expand, Pango::EllipsizeMode ellipsize,
                                bool resizable)
{
  tune_column(m_view, index, width, expand, ellipsize, resizable);
}

/* 0.9.7-2 (UL-10): the new-packages Package column spans Package + Old
 * version, so its Version and Size columns start under New version and Size. */
void UpdatesWindow::sync_new_columns()
{
  const int widths[3] = {
      (m_view.get_column(0) ? m_view.get_column(0)->get_width() : 0) +
          (m_view.get_column(1) ? m_view.get_column(1)->get_width() : 0),
      m_view.get_column(2) ? m_view.get_column(2)->get_width() : 0,
      m_view.get_column(3) ? m_view.get_column(3)->get_width() : 0,
  };
  for (int i = 0; i < 3; ++i) {
    Gtk::TreeViewColumn* column = m_new_view.get_column(i);
    if (column != nullptr && widths[i] > 0 && column->get_fixed_width() != widths[i]) {
      column->set_min_width(widths[i]);
      column->set_fixed_width(widths[i]);
    }
  }
}

void UpdatesWindow::tune_column(Gtk::TreeView& view, int index, int width, bool expand,
                                Pango::EllipsizeMode ellipsize, bool resizable)
{
  Gtk::TreeViewColumn* column = view.get_column(index);
  if (column == nullptr)
    return;
  column->set_sizing(Gtk::TREE_VIEW_COLUMN_FIXED);
  column->set_fixed_width(width);
  column->set_min_width(resizable ? 96 : width);
  column->set_resizable(resizable);
  column->set_expand(expand);
  if (auto* cell = dynamic_cast<Gtk::CellRendererText*>(column->get_first_cell()))
    cell->property_ellipsize() = ellipsize;
}

bool UpdatesWindow::on_view_tooltip(int x, int y, bool /*keyboard_tooltip*/,
                                    const Glib::RefPtr<Gtk::Tooltip>& tooltip)
{
  Gtk::TreeModel::Path path;
  Gtk::TreeViewColumn* column = nullptr;
  int cell_x = 0;
  int cell_y = 0;
  if (!m_view.get_path_at_pos(x, y, path, column, cell_x, cell_y) || column == nullptr)
    return false;
  const std::vector<Gtk::TreeViewColumn*> columns = m_view.get_columns();
  const auto found = std::find(columns.begin(), columns.end(), column);
  if (found == columns.end())
    return false;
  const int index = static_cast<int>(found - columns.begin());
  if (index != 1 && index != 2)
    return false;
  auto iter = m_store->get_iter(path);
  if (!iter)
    return false;
  const Glib::ustring tip = (*iter)[m_cols.version_tip];
  if (tip.empty())
    return false;
  tooltip->set_text(tip);
  m_view.set_tooltip_cell(tooltip, &path, column, nullptr);
  return true;
}

/* 0.9.5-3: one fixed order in every state, the order the post-install
 * Restart state has always used, so buttons never jump when one appears or
 * the default changes. Hidden buttons take no space. */
void UpdatesWindow::apply_button_order()
{
  Gtk::Button* buttons[] = {&m_cancel, &m_install, &m_check, &m_repair, &m_cleanup, &m_restart};
  int pos = 0;
  for (Gtk::Button* button : buttons)
    gtk_box_reorder_child(GTK_BOX(m_buttons.gobj()), GTK_WIDGET(button->gobj()), pos++);
}

void UpdatesWindow::use_check_as_default()
{
  m_check.set_can_default(true);
  set_default(m_check);
  m_check.grab_default();
}

void UpdatesWindow::use_install_as_default()
{
  m_install.set_can_default(true);
  set_default(m_install);
  m_install.grab_default();
}

void UpdatesWindow::use_cancel_as_default()
{
  if (!m_cancel.get_sensitive())
    return;
  m_cancel.set_can_default(true);
  set_default(m_cancel);
  m_cancel.grab_default();
}

void UpdatesWindow::release_job_io()
{
  m_timeout.disconnect();
  m_pulse.disconnect();
  m_out_watch.disconnect();
  m_err_watch.disconnect();
  m_child_watch.disconnect();
  m_out_ch.reset();
  m_err_ch.reset();
  if (m_out_fd >= 0) {
    ::close(m_out_fd);
    m_out_fd = -1;
  }
  if (m_err_fd >= 0) {
    ::close(m_err_fd);
    m_err_fd = -1;
  }
}

void UpdatesWindow::request_stop()
{
  m_timeout.disconnect();
  if (m_install_committed || m_dpkg_started) {
    /* dpkg has started. Do not close the pipe: that used to cancel the rest
     * of the install after the current package finished configuring. */
    m_cancel.set_sensitive(false);
    m_check.set_sensitive(false);
    m_install.set_sensitive(false);
    m_commit_note.show();
    if (m_dpkg_started)
      set_status_text("Configuring packages…");
    return;
  }
  m_stopping = true;
  /* Closing the pipe is the cancel. The helper stops apt-get during
   * download. It will not signal a configuring dpkg. Do not walk /proc. */
  if (m_cancel_fd >= 0) {
    ::close(m_cancel_fd);
    m_cancel_fd = -1;
  }
  const Job job = m_job;
  m_check.set_sensitive(false);
  m_install.set_sensitive(false);
  set_status_text(job == Job::Check ? "Stopping the update check…"
                                    : job == Job::Repair ? "Stopping the repair…" : job == Job::Cleanup ? "Stopping…" : "Stopping the update…");
  if (m_helper_ready || !m_have_pid)
    return;
  const pid_t child = static_cast<pid_t>(m_pid);
  if (child > 1)
    ::kill(child, SIGTERM);
  m_retry.disconnect();
  m_retry_pid = m_pid;
  m_retry_gen = m_spawn_gen;
  m_retry = Glib::signal_timeout().connect(sigc::mem_fun(*this, &UpdatesWindow::on_stop_retry), 250);
}

void UpdatesWindow::finish_job()
{
  m_retry.disconnect();
  m_phase_timer.disconnect();
  m_check_idle.disconnect();
  m_check_queued = false;
  ++m_spawn_gen;
  release_job_io();
  if (m_cancel_fd >= 0) {
    ::close(m_cancel_fd);
    m_cancel_fd = -1;
  }
  if (m_have_pid) {
    Glib::spawn_close_pid(m_pid);
    m_have_pid = false;
    m_pid = 0;
  }
  m_job = Job::None;
  m_helper_ready = false;
  m_dpkg_started = false;
  m_install_committed = false;
  m_stop_was_timeout = false;
  m_stopping = false;
  m_stopped_job = Job::None;
  m_markers.clear();
  m_err_partial.clear();
  m_phase.clear();
  m_progress_line.clear();
  m_phase_mark_us = 0;
  m_progress_mark_us = 0;
  m_inhibit_relaxed = false;
  m_stall_notice_sent = false;
  m_stall_inhibit_sent = false;
  m_delay_inhibit = false;
  m_progress_percent = -1;
  m_commit_note.hide();
  release_inhibitors();
  update_logout_warning();
}

void UpdatesWindow::arm_job_timeout()
{
  /* Once dpkg has started, the install is not on a kill clock. */
  if (m_dpkg_started || m_install_committed || m_job == Job::None)
    return;
  const int fallback = installing() ? kInstallTimeoutMs : kCheckTimeoutMs;
  m_timeout.disconnect();
  m_timeout = Glib::signal_timeout().connect(sigc::mem_fun(*this, &UpdatesWindow::on_timeout),
                                             gui_timeout_ms(fallback));
}

void UpdatesWindow::start_helper(const std::vector<std::string>& helper_args, Job job, int timeout_ms)
{
  m_retry.disconnect();
  if (m_closing || m_job != Job::None || m_have_pid)
    return;

  ++m_spawn_gen;
  m_stdout.clear();
  m_stderr.clear();
  m_out_cap = CaptureBuf{};
  m_markers.clear();
  m_err_partial.clear();
  m_stderr_first_error.clear();
  m_helper_ready = false;
  m_dpkg_started = false;
  m_install_committed = false;
  m_stop_was_timeout = false;
  m_stopping = false;
  m_phase.clear();
  m_progress_line.clear();
  m_phase_mark_us = 0;
  m_progress_mark_us = 0;
  m_inhibit_relaxed = false;
  m_stall_notice_sent = false;
  m_stall_inhibit_sent = false;
  m_delay_inhibit = false;
  m_stall_notifications = 0;
  m_progress_percent = -1;
  m_commit_note.hide();
  m_job = job;

  int cancel_pipe[2] = {-1, -1};
  if (pipe(cancel_pipe) != 0) {
    m_job = Job::None;
    set_idle_status("Could not start the update helper (could not create a pipe).");
    m_install.set_sensitive(!m_store->children().empty());
    return;
  }
  const int cancel_read = cancel_pipe[0];
  const int cancel_write = cancel_pipe[1];
  /* Child must not keep the write end across pkexec's exec, or the helper
   * never observes EOF. FD_CLOEXEC drops it even if child setup is skipped. */
  fcntl(cancel_write, F_SETFD, FD_CLOEXEC);

  std::vector<std::string> argv;
  argv.push_back(pkexec_path());
  argv.push_back(kHelperPath);
  for (const auto& arg : helper_args)
    argv.push_back(arg);

  /* pkexec keeps stdin and closes every other fd on exec. The write end is
   * closed in the child so the helper sees EOF when we cancel. */
  auto child_setup = [cancel_read, cancel_write]() {
    setpgid(0, 0);
    if (dup2(cancel_read, STDIN_FILENO) < 0)
      _exit(127);
    if (cancel_read != STDIN_FILENO)
      ::close(cancel_read);
    if (cancel_write != STDIN_FILENO)
      ::close(cancel_write);
  };

  int out_fd = -1;
  int err_fd = -1;
  Glib::Pid pid = 0;
  try {
    /* Absolute /usr/bin/pkexec. Do not search PATH. */
    Glib::spawn_async_with_pipes(std::string(), argv, Glib::SPAWN_DO_NOT_REAP_CHILD, child_setup,
                                 &pid, nullptr, &out_fd, &err_fd);
  } catch (const Glib::SpawnError&) {
    ::close(cancel_read);
    ::close(cancel_write);
    m_job = Job::None;
    set_idle_status("Could not run /usr/bin/pkexec. Install policykit-1 and try again.");
    m_install.set_sensitive(!m_store->children().empty());
    return;
  }

  ::close(cancel_read);
  setpgid(static_cast<pid_t>(pid), static_cast<pid_t>(pid));
  m_cancel_fd = cancel_write;
  m_pid = pid;
  m_have_pid = true;
  m_out_fd = out_fd;
  m_err_fd = err_fd;

  /* A blocking read_chars() fills its buffer. The helper writes little until
   * apt exits, so a blocking read freezes the main loop and a close is ignored. */
  fcntl(out_fd, F_SETFL, O_NONBLOCK);
  fcntl(err_fd, F_SETFL, O_NONBLOCK);
  m_out_ch = Glib::IOChannel::create_from_fd(out_fd);
  m_err_ch = Glib::IOChannel::create_from_fd(err_fd);
  try {
    m_out_ch->set_encoding("");
    m_err_ch->set_encoding("");
    m_out_ch->set_flags(Glib::IO_FLAG_NONBLOCK);
    m_err_ch->set_flags(Glib::IO_FLAG_NONBLOCK);
  } catch (const Glib::Exception&) {
  }
  m_out_ch->set_close_on_unref(false);
  m_err_ch->set_close_on_unref(false);

  m_out_watch = Glib::signal_io().connect(sigc::mem_fun(*this, &UpdatesWindow::on_stdout), out_fd,
                                          Glib::IO_IN | Glib::IO_HUP | Glib::IO_ERR);
  m_err_watch = Glib::signal_io().connect(sigc::mem_fun(*this, &UpdatesWindow::on_stderr), err_fd,
                                          Glib::IO_IN | Glib::IO_HUP | Glib::IO_ERR);
  m_child_watch =
      Glib::signal_child_watch().connect(sigc::mem_fun(*this, &UpdatesWindow::on_child_exited), pid);
  m_timeout = Glib::signal_timeout().connect(sigc::mem_fun(*this, &UpdatesWindow::on_timeout),
                                             timeout_ms);
}

void UpdatesWindow::append_stdout(const char* data, std::size_t n)
{
  capture_append(m_out_cap, data, n);
}

void UpdatesWindow::append_stderr(const char* data, std::size_t n)
{
  if (data == nullptr || n == 0)
    return;
  m_err_partial.append(data, n);
  std::string::size_type pos = 0;
  while ((pos = m_err_partial.find('\n')) != std::string::npos) {
    std::string line = m_err_partial.substr(0, pos);
    m_err_partial.erase(0, pos + 1);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line == "HELPER_READY" || line == "DPKG_STARTED" || line == "DPKG_IDLE")
      m_markers += line + "\n";
    else if (line.compare(0, 6, "PHASE ") == 0) {
      const Glib::ustring next(line.substr(6));
      const auto started = m_markers.rfind("DPKG_STARTED\n");
      const auto idle = m_markers.rfind("DPKG_IDLE\n");
      const bool dpkg_on =
          started != std::string::npos && (idle == std::string::npos || started > idle);
      if (next != m_phase && !dpkg_on) {
        m_phase_mark_us = g_get_monotonic_time();
        m_progress_percent = -1;
      }
      m_phase = next;
    }
    else if (line.compare(0, 9, "PROGRESS ") == 0) {
      std::string raw = line.substr(9);
      if (raw.size() > 240)
        raw.resize(240);
      /* A spaces-only clear-line, or an Inst/Conf plan line, must not blank
       * the status or drop the percent the bar is already showing. A
       * placeholder such as [Working] updates the percent and leaves the
       * package name that is already on screen. */
      const AptProgressNote note = apt_progress_note(raw, std::string(m_progress_line));
      if (note.replace_shown) {
        m_progress_line = note.shown;
        if (m_progress_line.size() > 240)
          m_progress_line.resize(240);
      }
      if (note.have_percent)
        m_progress_percent = note.percent;
      if (m_progress_percent >= 0 && m_progress.get_visible()) {
        m_progress.set_show_text(true);
        m_progress.set_text(std::to_string(m_progress_percent) + "%");
        m_progress.set_fraction(static_cast<double>(m_progress_percent) / 100.0);
      }
    }
    if (m_stderr_first_error.empty() && line.compare(0, 2, "E:") == 0) {
      if (line.size() > 2048)
        line.resize(2048);
      m_stderr_first_error = line;
    }
  }
  if (m_err_partial.size() > 8192)
    m_err_partial.clear();

  if (m_stderr.size() + n <= kAptCaptureCap) {
    m_stderr.append(data, n);
    return;
  }
  if (n >= kAptCaptureCap) {
    m_stderr.assign(data + (n - kAptCaptureCap), kAptCaptureCap);
    return;
  }
  m_stderr.append(data, n);
  m_stderr.erase(0, m_stderr.size() - kAptCaptureCap);
}

std::string UpdatesWindow::stderr_text() const
{
  std::string err = strip_helper_markers(m_stderr);
  if (!m_stderr_first_error.empty() && err.find(m_stderr_first_error) == std::string::npos)
    err = m_stderr_first_error + "\n" + err;
  return err;
}

bool UpdatesWindow::on_stdout(Glib::IOCondition cond)
{
  if (!m_out_ch)
    return false;
  if (cond & (Glib::IO_IN | Glib::IO_HUP | Glib::IO_ERR)) {
    gchar buf[4096];
    gsize n = 0;
    const Glib::IOStatus st = m_out_ch->read(buf, sizeof buf, n);
    if (n > 0)
      append_stdout(buf, n);
    if (st == Glib::IO_STATUS_AGAIN)
      return true;
    if (st == Glib::IO_STATUS_EOF || (cond & (Glib::IO_HUP | Glib::IO_ERR)))
      return false;
  }
  return true;
}

bool UpdatesWindow::on_stderr(Glib::IOCondition cond)
{
  if (!m_err_ch)
    return false;
  if (cond & (Glib::IO_IN | Glib::IO_HUP | Glib::IO_ERR)) {
    gchar buf[4096];
    gsize n = 0;
    const Glib::IOStatus st = m_err_ch->read(buf, sizeof buf, n);
    if (n > 0)
      append_stderr(buf, n);
    if (n > 0) {
      note_helper_activity();
      maybe_rearm_job_timeout();
      maybe_note_dpkg();
      apply_phase_status();
    }
    if (st == Glib::IO_STATUS_AGAIN)
      return true;
    if (st == Glib::IO_STATUS_EOF || (cond & (Glib::IO_HUP | Glib::IO_ERR)))
      return false;
  }
  return true;
}

void UpdatesWindow::maybe_rearm_job_timeout()
{
  if (m_helper_ready || m_job == Job::None)
    return;
  if (m_markers.find("HELPER_READY\n") == std::string::npos)
    return;
  m_helper_ready = true;
  arm_phase_timer();
  show_job_progress();
  if (!m_dpkg_started && m_phase.empty() && m_progress_line.empty())
    set_status_text(m_job == Job::Repair    ? "Repairing…"
                    : m_job == Job::Cleanup ? "Removing unused packages…"
                    : m_job == Job::Install ? "Installing updates…"
                                            : "Checking for updates…");
  apply_phase_status();
  if (m_dpkg_started || m_install_committed)
    return;
  arm_job_timeout();
}

void UpdatesWindow::maybe_note_dpkg()
{
  const auto started = m_markers.rfind("DPKG_STARTED\n");
  const auto idle = m_markers.rfind("DPKG_IDLE\n");
  const bool on = started != std::string::npos && (idle == std::string::npos || started > idle);
  if (on == m_dpkg_started)
    return;
  m_dpkg_started = on;
  if (on) {
    m_progress_percent = -1;
    if (installing())
      m_install_committed = true;
    m_timeout.disconnect();
    m_retry.disconnect();
    m_stop_was_timeout = false;
    m_stopping = false;
    m_phase_mark_us = g_get_monotonic_time();
    m_progress_mark_us = m_phase_mark_us;
    arm_phase_timer();
    set_status_text("Configuring packages…");
    if (m_install_committed) {
      m_cancel.set_sensitive(false);
      m_commit_note.show();
    }
    return;
  }
  if (m_job == Job::None)
    return;
  if (m_install_committed)
    m_cancel.set_sensitive(false);
  /* The configure clock stops when dpkg goes idle. The next stretch is the
   * download of the following package, timed from now. */
  m_phase_mark_us = g_get_monotonic_time();
  arm_job_timeout();
  apply_phase_status();
  if (m_progress_line.empty() && m_phase.empty())
    set_status_text(m_job == Job::Repair    ? "Repairing…"
                    : m_job == Job::Cleanup ? "Removing unused packages…"
                    : m_job == Job::Install ? "Installing updates…"
                                            : "Checking for updates…");
}

void UpdatesWindow::present_outcome(const JobOutcome& outcome, const std::vector<PackageUpgrade>& packages,
                                     const std::vector<PackageUpgrade>& new_packages)
{
  if (outcome.packages == PackageListAction::Show) {
    show_packages(packages);
    show_new_packages(new_packages);
  } else if (outcome.packages == PackageListAction::Hide)
    hide_package_list();
  set_idle_status(outcome.status);
  m_check.set_sensitive(outcome.check_enabled);
  m_install.set_sensitive(outcome.install_enabled);
  hide_restart_note();
  if (outcome.offer_restart) {
    /* The job's own restart sentence is in the status (post-install). */
    show_restart(true);
  } else {
    m_restart.set_sensitive(false);
    m_restart.hide();
    /* 0.9.5-2/-4: a restart the system still needs is offered after every
     * job, failed or not, in its own line outside the status scroller. */
    offer_restart_for_marker();
  }
}

void UpdatesWindow::show_restart(bool make_default)
{
  m_restart.show();
  m_restart.set_sensitive(true);
  m_restart.set_can_default(true);
  if (make_default) {
    set_default(m_restart);
    m_restart.grab_default();
  }
  /* 0.9.7-2 (UL-2): the fit sets width and height for the new button row. */
  queue_fit();
}

void UpdatesWindow::offer_restart_for_marker()
{
  if (m_restart.get_visible())
    return;
  const RebootMarker marker = read_reboot_marker();
  if (!marker.present)
    return;
  /* 0.9.5-4: the notice has its own label above the status. In the status
   * text it was appended after a partial-fetch warning ("W: Failed to
   * fetch ...") and the 160px status scroller hid it below the fold. */
  m_restart_note.set_text(reboot_marker_sentence(marker));
  m_restart_note.show();
  show_restart(false);
}

void UpdatesWindow::hide_restart_note()
{
  m_restart_note.hide();
  m_restart_note.set_text("");
}

void UpdatesWindow::show_timeout_message(Job job, bool helper_ready)
{
  if (job == Job::Repair) {
    /* Round 11: the password prompt for Repair is a repair, not an install. */
    present_outcome(outcome_repair_timeout(helper_ready), {}, {});
    m_repair.show();
    m_repair.set_sensitive(true);
    set_default(m_repair);
    m_repair.grab_default();
    queue_fit();
    return;
  }
  const bool keep = !m_store->children().empty();
  if (job == Job::Cleanup) {
    JobOutcome outcome;
    outcome.install_enabled = keep;
    outcome.status = helper_ready ? "Removing unused packages took too long and was stopped."
                                  : "Timed out waiting for authentication. Nothing was removed.";
    present_outcome(outcome, {}, {});
    offer_cleanup(m_unused);
    return;
  }
  const JobOutcome outcome = outcome_timeout(job == Job::Install, helper_ready, keep);
  present_outcome(outcome, {}, {});
}

bool UpdatesWindow::on_timeout()
{
  if (m_job == Job::None && !m_have_pid)
    return false;
  if (m_dpkg_started || m_install_committed) {
    m_cancel.set_sensitive(false);
    m_commit_note.show();
    if (m_dpkg_started)
      set_status_text("Configuring packages…");
    return false;
  }
  m_stopped_job = m_job == Job::None ? m_stopped_job : m_job;
  m_stop_was_timeout = true;
  request_stop();
  return false;
}

bool UpdatesWindow::on_stop_retry()
{
  /* One signal to the pkexec this timer was armed for. A later pkexec has a
   * different pid and generation and is left alone. */
  if (m_retry_gen != m_spawn_gen)
    return false;
  if (!m_have_pid || m_pid != m_retry_pid)
    return false;
  if (m_helper_ready || m_dpkg_started)
    return false;
  const pid_t child = static_cast<pid_t>(m_pid);
  if (child > 1)
    ::kill(child, SIGKILL);
  return false;
}

void UpdatesWindow::on_child_exited(Glib::Pid /*pid*/, int wait_status)
{
  /* Drain remaining output. */
  if (m_out_ch) {
    for (;;) {
      gchar buf[4096];
      gsize n = 0;
      const Glib::IOStatus st = m_out_ch->read(buf, sizeof buf, n);
      if (n > 0)
        append_stdout(buf, n);
      if (n == 0 || st == Glib::IO_STATUS_EOF || st == Glib::IO_STATUS_ERROR ||
          st == Glib::IO_STATUS_AGAIN)
        break;
    }
  }
  if (m_err_ch) {
    for (;;) {
      gchar buf[4096];
      gsize n = 0;
      const Glib::IOStatus st = m_err_ch->read(buf, sizeof buf, n);
      if (n > 0)
        append_stderr(buf, n);
      if (n == 0 || st == Glib::IO_STATUS_EOF || st == Glib::IO_STATUS_ERROR ||
          st == Glib::IO_STATUS_AGAIN)
        break;
    }
  }

  /* The last chunk can carry HELPER_READY or DPKG_STARTED after the watches
   * have stopped. Honor it before deciding this was an auth or apt timeout. */
  maybe_rearm_job_timeout();
  maybe_note_dpkg();

  const Job job = m_job;
  const bool timed_out = m_stop_was_timeout;
  const bool helper_ready = m_helper_ready;
  const bool check_again = m_check_after_job;
  const bool user_stopped = m_stopping;
  m_check_after_job = false;
  m_stdout = capture_text(m_out_cap);
  const std::string out = m_stdout;
  const std::string err = stderr_text();
  finish_job();

  if (timed_out) {
    show_timeout_message(job, helper_ready);
    if (check_again) {
      if (m_closing)
        m_check_after_job = true;
      else
        request_check();
    }
    return;
  }

  SimulateResult parsed = parse_protocol(out);
  if (parsed.status == SimulateResult::Error && parsed.error_msg == "No STATUS from helper") {
    const int exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
    const std::string auth = authentication_message(err, exit_code);
    if (!auth.empty())
      parsed.error_msg = auth;
    else if (!err.empty())
      parsed.error_msg = err;
  }

  /* Cancel wins over a success protocol that arrived after the pipe closed.
   * That includes a check that finished classifying kept-back packages. */
  if (user_stopped && !timed_out && job != Job::None) {
    const std::string want = job == Job::Install  ? "Install was cancelled"
                             : job == Job::Repair ? "Repair was cancelled"
                             : job == Job::Cleanup ? "Cleanup was cancelled"
                                                  : "Update check was cancelled";
    const bool said = parsed.status == SimulateResult::Error &&
                      parsed.error_msg.find("cancelled") != std::string::npos;
    if (!said) {
      parsed.status = SimulateResult::Error;
      parsed.error_msg = want;
    }
  }

  if (job == Job::Check)
    apply_check_result(parsed, wait_status);
  else if (job == Job::Install)
    apply_install_result(parsed, wait_status);
  else if (job == Job::Repair)
    apply_repair_result(parsed, wait_status);
  else if (job == Job::Cleanup)
    apply_cleanup_result(parsed, wait_status);
  else
    set_idle_status(m_status.get_text());

  /* The close dialog is the only reason Check stays blocked after the
   * helper has exited. Keep open and a finished Close both clear it. */
  if (m_close_dialog == nullptr)
    m_closing = false;

  if (m_background) {
    notify_and_leave(notification_body());
    return;
  }

  if (check_again) {
    if (m_closing)
      m_check_after_job = true;
    else
      request_check();
  }
}

void UpdatesWindow::apply_check_result(const SimulateResult& result, int wait_status)
{
  SimulateResult shown = result;
  const int exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
  if (shown.status == SimulateResult::Error &&
      (shown.error_msg.empty() || shown.error_msg == "No STATUS from helper")) {
    const std::string auth = authentication_message({}, exit_code);
    if (!auth.empty())
      shown.error_msg = auth;
  }
  const bool have_rows = !m_store->children().empty();
  present_outcome(outcome_check(shown, exit_code, have_rows), shown.packages, shown.new_packages);
  if (shown.status != SimulateResult::Error)
    offer_cleanup(shown.unused);
  if (shown.status != SimulateResult::Error)
    m_debconf_pkgs = shown.debconf_pkgs;
  offer_repair_for(shown);
}

void UpdatesWindow::offer_cleanup(const std::vector<std::string>& unused)
{
  m_unused = unused;
  if (m_unused.empty()) {
    m_cleanup.set_sensitive(false);
    m_cleanup.hide();
  } else {
    m_cleanup.show();
    m_cleanup.set_sensitive(true);
  }
  queue_fit();
}

void UpdatesWindow::apply_cleanup_result(const SimulateResult& result, int wait_status)
{
  SimulateResult shown = result;
  const int exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
  if (shown.status == SimulateResult::Error &&
      (shown.error_msg.empty() || shown.error_msg == "No STATUS from helper")) {
    const std::string auth = authentication_message({}, exit_code);
    if (!auth.empty())
      shown.error_msg = auth;
  }
  const bool have_rows = !m_store->children().empty();
  JobOutcome outcome = outcome_cleanup(shown, exit_code);
  outcome.install_enabled = have_rows;
  outcome.offer_restart = m_restart_pending;
  if (m_restart_pending)
    outcome.status += " Restart this computer to finish installing updates.";
  present_outcome(outcome, {}, {});
  if (shown.status == SimulateResult::Error && shown.unused.empty() &&
      shown.error_msg.find("changed") == std::string::npos)
    offer_cleanup(m_unused);
  else
    offer_cleanup(shown.unused);
  offer_repair_for(shown);
}

void UpdatesWindow::on_cleanup_clicked()
{
  if (m_closing || m_job != Job::None || m_have_pid || m_cleanup_dialog != nullptr || m_unused.empty())
    return;
  const std::size_t n = m_unused.size();
  const Glib::ustring primary = n == 1 ? "Remove 1 unused package?"
                                       : "Remove " + std::to_string(n) + " unused packages?";
  std::string list;
  const std::size_t shown = std::min<std::size_t>(n, 12);
  for (std::size_t i = 0; i < shown; ++i)
    list += (i == 0 ? "" : ", ") + m_unused[i];
  if (n > shown)
    list += ", and " + std::to_string(n - shown) + " more";
  auto* dialog = new Gtk::MessageDialog(*this, primary, false, Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
  dialog->set_secondary_text(n == 1 ? "It was installed to support other software and nothing needs it now: " +
                                          list + ".\nIts settings files are kept."
                                    : "These were installed to support other software and nothing needs them now: " +
                                          list + ".\nTheir settings files are kept.");
  dialog->add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dialog->add_button("_Remove", Gtk::RESPONSE_ACCEPT);
  dialog->set_default_response(Gtk::RESPONSE_CANCEL);
  m_cleanup_dialog = dialog;
  dialog->signal_response().connect([this](int response) {
    Gtk::MessageDialog* d = m_cleanup_dialog;
    m_cleanup_dialog = nullptr;
    if (d != nullptr) {
      d->hide();
      Glib::signal_idle().connect_once([d]() { delete d; });
    }
    if (response != Gtk::RESPONSE_ACCEPT || m_closing || m_job != Job::None || m_have_pid || m_unused.empty())
      return;
    std::vector<std::string> args = {"cleanup"};
    args.insert(args.end(), m_unused.begin(), m_unused.end());
    m_cleanup.set_sensitive(false);
    set_busy(true, "Waiting for authentication…");
    start_helper(args, Job::Cleanup, gui_timeout_ms(kAuthTimeoutMs));
    if (m_job != Job::None)
      acquire_inhibitors("Removing unused packages");
    update_logout_warning();
  });
  dialog->show();
}

void UpdatesWindow::apply_install_result(const SimulateResult& result, int wait_status)
{
  SimulateResult shown = result;
  const int exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
  if (shown.status == SimulateResult::Error &&
      (shown.error_msg.empty() || shown.error_msg == "No STATUS from helper")) {
    const std::string auth = authentication_message({}, exit_code);
    if (!auth.empty())
      shown.error_msg = auth;
  }
  const bool have_rows = !m_store->children().empty();
  const JobOutcome install_outcome = outcome_install(shown, exit_code, have_rows);
  if (install_outcome.offer_restart)
    m_restart_pending = true;
  present_outcome(install_outcome, shown.packages, shown.new_packages);
  if (shown.status == SimulateResult::Error && have_rows)
    refresh_rows_after_failure();
  /* Round 13 (U-4): a partly failed install still lists the setup answers
   * it chose for the packages that did get configured. */
  if (shown.status == SimulateResult::Error && !shown.debconf_answers.empty()) {
    Glib::ustring text = m_status.get_text();
    text += "\n" + debconf_answer_sentence(shown);
    set_idle_status(text);
    queue_fit();
  }
  offer_repair_for(shown);
  if (shown.status != SimulateResult::Error)
    offer_cleanup(shown.unused);
}

/* Round 11 (U-5): after a failed install some packages may already be on the
 * new version. Re-read dpkg's status: rows that are fully installed at the
 * new version leave the list, the rest show the version installed now, and
 * the status line says which were installed and which were not. */
void UpdatesWindow::refresh_rows_after_failure()
{
  const std::vector<DpkgPackageState> states = parse_dpkg_status(read_status_file());
  auto find_state = [&](const std::string& name) -> const DpkgPackageState* {
    for (const auto& st : states)
      if (st.name == name)
        return &st;
    return nullptr;
  };
  std::vector<std::string> installed;
  std::vector<std::string> pending;
  auto scan = [&](Glib::RefPtr<Gtk::ListStore> store, auto& name_col, auto& version_col,
                  Gtk::TreeModelColumn<Glib::ustring>* old_col) {
    auto children = store->children();
    for (auto iter = children.begin(); iter != children.end();) {
      const std::string name = static_cast<Glib::ustring>((*iter)[name_col]);
      const std::string want = static_cast<Glib::ustring>((*iter)[version_col]);
      const DpkgPackageState* st = find_state(name);
      if (st != nullptr && st->state == "installed" && deb_versions_match(st->version, want)) {
        installed.push_back(name);
        iter = store->erase(iter);
        continue;
      }
      pending.push_back(name);
      if (old_col != nullptr && st != nullptr) {
        Glib::ustring now = st->version;
        if (st->state != "installed")
          now += " (not set up)";
        (*iter)[*old_col] = now;
        (*iter)[m_cols.version_tip] = now + " → " + Glib::ustring(want);
      }
      ++iter;
    }
  };
  scan(m_store, m_cols.package, m_cols.new_version, &m_cols.old_version);
  if (m_new_store)
    scan(m_new_store, m_new_cols.package, m_new_cols.version, nullptr);
  if (installed.empty())
    return;
  auto join = [](const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size() && i < 20; ++i)
      out += (i ? ", " : "") + names[i];
    if (names.size() > 20)
      out += ", …";
    return out;
  };
  Glib::ustring text = m_status.get_text();
  text += "\nInstalled: " + join(installed) + ".";
  if (!pending.empty())
    text += "\nNot finished: " + join(pending) + ".";
  set_idle_status(text);
  if (m_new_store && m_new_store->children().empty()) {
    m_new_heading.hide();
    m_new_scroller.hide();
  }
  if (m_store->children().empty())
    hide_package_list();
  queue_fit();
}

void UpdatesWindow::offer_repair_for(const SimulateResult& result)
{
  if (result.status != SimulateResult::Error || !error_suggests_repair(result.error_msg)) {
    m_repair.hide();
    m_repair.set_sensitive(false);
    return;
  }
  m_repair.show();
  m_repair.set_sensitive(true);
  /* Nothing to install until the package system is repaired. */
  m_install.set_sensitive(false);
  set_default(m_repair);
  m_repair.grab_default();
  queue_fit();
}

void UpdatesWindow::apply_repair_result(const SimulateResult& result, int wait_status)
{
  SimulateResult shown = result;
  const int exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
  if (shown.status == SimulateResult::Error &&
      (shown.error_msg.empty() || shown.error_msg == "No STATUS from helper")) {
    const std::string auth = authentication_message({}, exit_code);
    shown.error_msg = auth.empty() ? "Repair did not finish." : auth;
  }
  hide_package_list();
  m_install.set_sensitive(false);
  m_check.set_sensitive(true);
  if (shown.status == SimulateResult::Success) {
    Glib::ustring text = "Repair finished. Check for updates to continue.";
    if (!shown.conffiles_kept.empty())
      text += " Your changed settings files were kept.";
    /* Round 14 (U-4): Repair also answers setup questions. */
    if (!shown.debconf_answers.empty())
      text += "\n" + debconf_answer_sentence(shown);
    set_idle_status(text);
    m_repair.hide();
    m_repair.set_sensitive(false);
    use_check_as_default();
    offer_restart_for_marker();
    return;
  }
  {
    Glib::ustring text = friendly_job_error(shown.error_msg, JobKind::Install);
    if (!shown.debconf_answers.empty())
      text += "\n" + debconf_answer_sentence(shown);
    set_idle_status(text);
  }
  /* A cancelled or failed repair can be tried again; a refused removal cannot. */
  const bool again = error_suggests_repair(shown.error_msg) ||
                     shown.error_msg.find("cancelled") != std::string::npos;
  if (again) {
    m_repair.show();
    m_repair.set_sensitive(true);
    set_default(m_repair);
    m_repair.grab_default();
  } else {
    m_repair.hide();
    m_repair.set_sensitive(false);
    use_check_as_default();
  }
  offer_restart_for_marker();
  queue_fit();
}

void UpdatesWindow::on_repair_clicked()
{
  if (m_closing || m_job != Job::None || m_have_pid || m_new_dialog != nullptr)
    return;
  set_busy(true, "Waiting for authentication…");
  start_helper({"repair"}, Job::Repair, gui_timeout_ms(kAuthTimeoutMs));
  if (m_job != Job::None)
    acquire_inhibitors("Repairing software updates");
  update_logout_warning();
}

void UpdatesWindow::on_about()
{
  Gtk::AboutDialog dialog;
  dialog.set_transient_for(*this);
  dialog.set_program_name(lcos_updates::kProductName);
  dialog.set_version(lcos_updates::kVersion);
  dialog.set_comments("Updater for the Lunduke Computer Operating System");
  dialog.set_copyright("Copyright © 2026 The Lunduke Journal");
  dialog.set_license_type(Gtk::LICENSE_GPL_3_0);
  dialog.set_wrap_license(true);
  dialog.set_website("https://lunduke.com");
  dialog.set_website_label("lunduke.com");
  dialog.set_logo_icon_name(lcos_updates::kIconName);
  dialog.run();
}

bool UpdatesWindow::prepare_close()
{
  m_check_idle.disconnect();
  m_check_queued = false;
  if (m_close_dialog != nullptr)
    return false;
  if ((m_install_committed || m_dpkg_started) && m_have_pid && !m_background) {
    m_closing = true;
    show_close_dialog();
    return false;
  }
  if (install_downloading() && !m_background) {
    m_closing = true;
    m_download_stop_hides = true;
    show_download_dialog();
    return false;
  }
  m_closing = true;
  return true;
}

bool UpdatesWindow::install_downloading() const
{
  return m_job == Job::Install && m_have_pid && !m_dpkg_started && !m_install_committed &&
         m_phase == "download";
}

void UpdatesWindow::show_close_dialog()
{
  if (m_close_dialog != nullptr)
    return;
  /* Round 11: a repair is named as a repair. */
  const bool repairing = m_job == Job::Repair;
  m_close_primary = m_job == Job::Cleanup ? "Removing unused packages will keep running."
                    : repairing           ? "The repair will keep running."
                                          : "The install will keep running.";
  m_close_secondary = repairing ? "It will finish setting up packages in the background."
                                : "It will finish in the background.";
  auto* dialog = new Gtk::MessageDialog(*this, m_close_primary, false, Gtk::MESSAGE_WARNING,
                                        Gtk::BUTTONS_NONE, true);
  dialog->set_secondary_text(m_close_secondary);
  dialog->add_button("_Keep open", Gtk::RESPONSE_CANCEL);
  dialog->add_button("_Close", Gtk::RESPONSE_CLOSE);
  dialog->set_default_response(Gtk::RESPONSE_CANCEL);
  m_close_dialog = dialog;
  dialog->signal_response().connect([this](int response) {
    Gtk::MessageDialog* dying = m_close_dialog;
    m_close_dialog = nullptr;
    if (dying != nullptr)
      dying->hide();
    Glib::signal_idle().connect_once([dying]() { delete dying; });
    if (response == Gtk::RESPONSE_CLOSE) {
      /* The helper already exited behind the dialog. Notify with the result
       * that is on screen and quit. Do not hold a process that is gone. */
      if (m_job == Job::None && !m_have_pid) {
        m_closing = false;
        m_leave_helper_running = false;
        m_background = true;
        hide();
        notify_and_leave(notification_body());
        return;
      }
      m_leave_helper_running = true;
      m_background = true;
      if (auto app = get_application()) {
        app->hold();
        m_app_held = true;
      }
      hide();
      return;
    }
    m_closing = false;
    if (m_check_after_job && m_job == Job::None && !m_have_pid)
      request_check();
  });
  dialog->show_all();
}

void UpdatesWindow::show_download_dialog()
{
  if (m_close_dialog != nullptr)
    return;
  m_ask_download = true;
  m_close_primary = "Stop downloading?";
  m_close_secondary = "Nothing will be installed.";
  auto* dialog = new Gtk::MessageDialog(*this, m_close_primary, false, Gtk::MESSAGE_QUESTION,
                                        Gtk::BUTTONS_NONE, true);
  dialog->set_secondary_text(m_close_secondary);
  dialog->add_button("_Keep installing", Gtk::RESPONSE_CANCEL);
  dialog->add_button("_Stop downloading", Gtk::RESPONSE_CLOSE);
  dialog->set_default_response(Gtk::RESPONSE_CANCEL);
  m_close_dialog = dialog;
  dialog->signal_response().connect([this](int response) {
    Gtk::MessageDialog* dying = m_close_dialog;
    m_close_dialog = nullptr;
    const bool hide_window = m_download_stop_hides;
    m_download_stop_hides = false;
    m_ask_download = false;
    if (dying != nullptr)
      dying->hide();
    Glib::signal_idle().connect_once([dying]() { delete dying; });
    if (response != Gtk::RESPONSE_CLOSE) {
      m_closing = false;
      if (m_check_after_job && m_job == Job::None && !m_have_pid)
        request_check();
      return;
    }
    request_stop();
    if (!hide_window) {
      m_closing = false;
      return;
    }
    m_leave_helper_running = false;
    m_background = true;
    if (auto app = get_application()) {
      app->hold();
      m_app_held = true;
    }
    hide();
  });
  dialog->show_all();
}

void UpdatesWindow::on_restart_clicked()
{
  if (!m_restart.get_sensitive() || m_restart_dialog != nullptr || m_job != Job::None)
    return;
  m_restart_primary = "Restart this computer now?";
  m_restart_secondary =
      "The computer will restart now. Open applications will be closed, so save your work first.";
  auto* dialog = new Gtk::MessageDialog(*this, m_restart_primary, false, Gtk::MESSAGE_QUESTION,
                                        Gtk::BUTTONS_NONE, true);
  dialog->set_secondary_text(m_restart_secondary);
  dialog->add_button("_Don't restart", Gtk::RESPONSE_CANCEL);
  dialog->add_button("_Restart now", Gtk::RESPONSE_OK);
  dialog->set_default_response(Gtk::RESPONSE_CANCEL);
  m_restart_dialog = dialog;
  dialog->signal_response().connect([this](int response) {
    Gtk::MessageDialog* dying = m_restart_dialog;
    m_restart_dialog = nullptr;
    if (dying != nullptr)
      dying->hide();
    Glib::signal_idle().connect_once([dying]() { delete dying; });
    if (response == Gtk::RESPONSE_OK)
      spawn_reboot();
  });
  dialog->show_all();
}

void UpdatesWindow::spawn_reboot()
{
  m_restart.set_sensitive(false);
  const char* bin = loginctl_path();
  std::vector<std::string> argv;
  argv.emplace_back(bin);
  argv.emplace_back("reboot");
  int err_fd = -1;
  Glib::Pid pid = 0;
  try {
    Glib::spawn_async_with_pipes(std::string(), argv, Glib::SPAWN_DO_NOT_REAP_CHILD,
                                 sigc::slot<void>(), &pid, nullptr, nullptr, &err_fd);
  } catch (const Glib::Error&) {
    set_status_text("Could not restart this computer.");
    m_restart.set_sensitive(true);
    return;
  }
  if (m_reboot_err_fd >= 0)
    ::close(m_reboot_err_fd);
  m_reboot_err_fd = err_fd;
  if (m_reboot_err_fd >= 0) {
    const int flags = fcntl(m_reboot_err_fd, F_GETFL, 0);
    if (flags >= 0)
      fcntl(m_reboot_err_fd, F_SETFL, flags | O_NONBLOCK);
  }
  set_status_text("Restarting…");
  m_reboot_watch.disconnect();
  m_reboot_watch = Glib::signal_child_watch().connect(
      [this](Glib::Pid child, int wait_status) {
        Glib::spawn_close_pid(child);
        m_reboot_watch.disconnect();
        const std::string reason = read_fd_text(m_reboot_err_fd);
        if (m_reboot_err_fd >= 0) {
          ::close(m_reboot_err_fd);
          m_reboot_err_fd = -1;
        }
        const bool ok = WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0;
        if (!ok) {
          set_status_text(restart_failure_text(reason));
          m_restart.set_sensitive(true);
        }
      },
      pid);
}

void UpdatesWindow::on_quit()
{
  if (!prepare_close())
    return;
  hide();
}

bool UpdatesWindow::on_delete_event(GdkEventAny* event)
{
  if (!prepare_close())
    return true;
  return Gtk::ApplicationWindow::on_delete_event(event);
}

void UpdatesWindow::on_cancel_clicked()
{
  if (m_job == Job::None && !m_have_pid)
    return;
  if (m_close_dialog != nullptr)
    return;
  if (install_downloading()) {
    m_download_stop_hides = false;
    show_download_dialog();
    return;
  }
  request_stop();
}

void UpdatesWindow::on_check_clicked()
{
  if (m_closing || m_job != Job::None || m_have_pid)
    return;
  /* Keep the current rows until this check returns a definitive result.
   * The password dialog is not the check yet. */
  set_busy(true, "Waiting for authentication…");
  start_helper({"simulate"}, Job::Check, gui_timeout_ms(kAuthTimeoutMs));
  if (m_job != Job::None)
    acquire_inhibitors("Checking for updates");
  update_logout_warning();
}

void UpdatesWindow::start_reviewed_install()
{
  if (m_closing || m_job != Job::None || m_have_pid)
    return;
  std::vector<std::string> args;
  args.push_back("upgrade");
  const auto children = m_store->children();
  for (const auto& row : children) {
    const std::string name = static_cast<Glib::ustring>((*row)[m_cols.package]);
    const std::string ver = static_cast<Glib::ustring>((*row)[m_cols.new_version]);
    if (name.empty() || ver.empty())
      continue;
    args.push_back(name + "=" + ver);
  }
  if (m_new_store) {
    const auto fresh = m_new_store->children();
    for (const auto& row : fresh) {
      const std::string name = static_cast<Glib::ustring>((*row)[m_new_cols.package]);
      const std::string ver = static_cast<Glib::ustring>((*row)[m_new_cols.version]);
      if (name.empty() || ver.empty())
        continue;
      args.push_back(name + "=" + ver);
    }
  }
  if (args.size() < 2)
    return;
  set_busy(true, "Waiting for authentication…");
  start_helper(args, Job::Install, gui_timeout_ms(kAuthTimeoutMs));
  if (m_job != Job::None)
    acquire_inhibitors("Installing updates");
  update_logout_warning();
}

void UpdatesWindow::confirm_new_packages()
{
  const bool have_new = m_new_store && !m_new_store->children().empty();
  if (m_new_dialog != nullptr || (!have_new && m_debconf_pkgs.empty()))
    return;
  std::string names;
  /* 0.9.7-2 (UL-13): name at most 12, like the cleanup dialog, so a long
   * list does not grow the dialog past the screen. */
  std::size_t named = 0;
  std::size_t total = 0;
  const auto fresh = m_new_store->children();
  for (const auto& row : fresh) {
    const std::string name = static_cast<Glib::ustring>((*row)[m_new_cols.package]);
    if (name.empty())
      continue;
    ++total;
    if (named >= 12)
      continue;
    if (!names.empty())
      names += ", ";
    names += name;
    ++named;
  }
  if (total > named)
    names += ", and " + std::to_string(total - named) + " more";
  m_new_primary = have_new ? "Install new packages with these updates?" : "Install these updates?";
  m_new_secondary = have_new ? "These new packages will be installed: " + names + "." : std::string();
  /* Round 12 (U-1): say beforehand that setup questions get default answers. */
  const std::string notice = debconf_review_notice(m_debconf_pkgs);
  if (!notice.empty())
    m_new_secondary += (m_new_secondary.empty() ? "" : "\n\n") + notice;
  auto* dialog = new Gtk::MessageDialog(*this, m_new_primary, false, Gtk::MESSAGE_QUESTION,
                                        Gtk::BUTTONS_NONE, true);
  dialog->set_secondary_text(m_new_secondary);
  dialog->add_button("_Don't install", Gtk::RESPONSE_CANCEL);
  dialog->add_button("_Install updates", Gtk::RESPONSE_OK);
  dialog->set_default_response(Gtk::RESPONSE_CANCEL);
  m_new_dialog = dialog;
  dialog->signal_response().connect([this](int response) {
    Gtk::MessageDialog* dying = m_new_dialog;
    m_new_dialog = nullptr;
    if (dying != nullptr)
      dying->hide();
    Glib::signal_idle().connect_once([dying]() { delete dying; });
    if (response == Gtk::RESPONSE_OK)
      start_reviewed_install();
  });
  dialog->show_all();
}

void UpdatesWindow::on_install_clicked()
{
  if (m_closing || m_job != Job::None || m_have_pid || m_new_dialog != nullptr)
    return;
  if ((m_new_store && !m_new_store->children().empty()) || !m_debconf_pkgs.empty()) {
    confirm_new_packages();
    return;
  }
  start_reviewed_install();
}

void UpdatesWindow::acquire_inhibitors(const Glib::ustring& reason)
{
  release_inhibitors();
  Gtk::Application* app = nullptr;
  const auto ref = get_application();
  if (ref)
    app = ref.operator->();
  const InhibitHold hold = take_inhibitors(app, *this, reason);
  m_logind_fd = hold.logind_fd;
  m_inhibit_cookie = hold.cookie;
  m_inhibit_mode = m_logind_fd >= 0 ? "block" : "";
}

void UpdatesWindow::release_inhibitors()
{
  if (m_logind_fd >= 0) {
    ::close(m_logind_fd);
    m_logind_fd = -1;
  }
  if (m_inhibit_cookie != 0) {
    if (auto app = get_application())
      app->uninhibit(m_inhibit_cookie);
    m_inhibit_cookie = 0;
  }
  m_inhibit_mode.clear();
}

void UpdatesWindow::update_logout_warning()
{
  const bool show = installing() && m_logind_fd < 0 && m_inhibit_cookie == 0;
  if (show) {
    m_warning.set_text(m_job == Job::Cleanup ? "Don't log out or shut down until the unused packages are removed."
                       : m_job == Job::Repair ? "Don't log out or shut down until the repair finishes."
                                            : "Don't log out or shut down until the install finishes.");
    m_warning.show();
  } else {
    m_warning.hide();
  }
}

Glib::ustring UpdatesWindow::phase_age_suffix() const
{
  if (m_phase_mark_us <= 0)
    return {};
  const int sec = static_cast<int>((g_get_monotonic_time() - m_phase_mark_us) / G_USEC_PER_SEC);
  if (sec < 1)
    return {};
  if (sec < 60)
    return " (" + std::to_string(sec) + (sec == 1 ? " second)" : " seconds)");
  const int minutes = sec / 60;
  return " (" + std::to_string(minutes) + (minutes == 1 ? " minute)" : " minutes)");
}

void UpdatesWindow::refresh_commit_note()
{
  if (!m_install_committed)
    return;
  Glib::ustring note = m_job == Job::Cleanup ? "Removing unused packages will finish on its own."
                       : m_job == Job::Repair ? "This repair will finish on its own."
                                            : "This install will finish on its own.";
  const int sec = m_phase_mark_us > 0
                      ? static_cast<int>((g_get_monotonic_time() - m_phase_mark_us) / G_USEC_PER_SEC)
                      : 0;
  Glib::ustring duration;
  if (sec >= 1) {
    if (sec < 60)
      duration = " for " + std::to_string(sec) + (sec == 1 ? " second" : " seconds");
    else {
      const int minutes = sec / 60;
      duration = " for " + std::to_string(minutes) + (minutes == 1 ? " minute" : " minutes");
    }
  }
  if (m_dpkg_started) {
    const Glib::ustring pkg = package_being_configured(m_progress_line);
    if (pkg.empty())
      note += " Configuring packages" + duration + ".";
    else
      note += " Configuring " + pkg + duration + ".";
  } else {
    note += " Downloading updates" + duration + ".";
  }
  m_commit_note.set_text(note);
  m_commit_note.show();
  queue_content_check();
}

void UpdatesWindow::apply_phase_status()
{
  if (m_job == Job::None || m_stopping || !m_helper_ready)
    return;
  if (m_install_committed && m_progress_mark_us > 0) {
    const int stalled = static_cast<int>((g_get_monotonic_time() - m_progress_mark_us) / G_USEC_PER_SEC);
    if (stalled >= stall_notice_sec())
      return;
  }
  Glib::ustring text;
  if (m_dpkg_started) {
    const Glib::ustring pkg = package_being_configured(m_progress_line);
    if (pkg.empty())
      text = "Configuring packages…";
    else
      text = "Configuring " + pkg + "…";
  } else if (progress_line_visible(m_progress_line) && !apt_plan_line(m_progress_line))
    text = friendly_progress_text(std::string(m_progress_line), std::string(m_phase));
  else if (m_phase == "refresh")
    text = "Refreshing package lists…";
  else if (m_phase == "download")
    text = "Downloading updates…";
  else if (m_phase == "configure")
    text = "Finishing the interrupted install…";
  else if (m_phase == "repair")
    text = "Installing missing dependencies…";
  else if (m_phase == "remove")
    text = "Removing unused packages…";
  else if (m_phase == "simulate")
    text = m_job == Job::Repair    ? "Checking for missing dependencies…"
           : m_job == Job::Cleanup ? "Checking which packages are unused…"
           : m_job == Job::Install ? "Checking the package list…"
                                   : "Checking for updates…";
  else
    return;
  if (!progress_has_count(text))
    text += phase_age_suffix();
  set_status_text(text);
  refresh_commit_note();
}

void UpdatesWindow::note_helper_activity()
{
  if (m_helper_ready)
    m_progress_mark_us = g_get_monotonic_time();
  if (!m_helper_ready || m_dpkg_started || m_install_committed || m_job == Job::None)
    return;
  if (m_phase.empty() && m_progress_line.empty())
    return;
  arm_job_timeout();
}

void UpdatesWindow::arm_phase_timer()
{
  if (m_phase_mark_us <= 0)
    m_phase_mark_us = g_get_monotonic_time();
  if (m_progress_mark_us <= 0)
    m_progress_mark_us = m_phase_mark_us;
  if (m_phase_timer.connected())
    return;
  m_phase_timer = Glib::signal_timeout().connect(sigc::mem_fun(*this, &UpdatesWindow::on_phase_tick), 1000);
}

void UpdatesWindow::relax_logind_inhibitor()
{
  if (m_inhibit_relaxed)
    return;
  m_inhibit_relaxed = true;
  const bool had_logind = m_logind_fd >= 0;
  if (m_logind_fd >= 0) {
    ::close(m_logind_fd);
    m_logind_fd = -1;
  }
  if (m_inhibit_cookie != 0) {
    if (auto app = get_application())
      app->uninhibit(m_inhibit_cookie);
    m_inhibit_cookie = 0;
  }
  m_delay_inhibit = false;
  if (had_logind) {
    const int fd = take_logind("Installing updates", "delay");
    if (fd >= 0) {
      m_logind_fd = fd;
      m_delay_inhibit = true;
      m_inhibit_mode = "delay";
    } else {
      m_inhibit_mode = "released";
    }
  } else {
    m_inhibit_mode = "released";
  }
  update_logout_warning();
}

void UpdatesWindow::send_stall_notification(const Glib::ustring& body)
{
  ++m_stall_notifications;
  m_notification = body;
  if (auto app = get_application()) {
    try {
      auto note = Gio::Notification::create(lcos_updates::kProductName);
      note->set_body(body);
      app->send_notification("lcos-updates-stall", note);
    } catch (const Glib::Error&) {
    }
  }
}

bool UpdatesWindow::on_phase_tick()
{
  if (m_job == Job::None || !m_helper_ready)
    return false;
  if (m_stopping)
    return true;
  const int stalled = m_progress_mark_us > 0
                          ? static_cast<int>((g_get_monotonic_time() - m_progress_mark_us) / G_USEC_PER_SEC)
                          : 0;
  const bool stalled_install = installing() && m_install_committed && stalled >= stall_notice_sec();
  if (stalled_install) {
    if (stalled >= stall_inhibit_sec())
      relax_logind_inhibitor();
    const int minutes = stalled / 60;
    Glib::ustring text = "Still installing — no progress for " + std::to_string(minutes) +
                         " minutes. The install is still running; don't turn off the computer.";
    if (m_inhibit_relaxed) {
      if (m_delay_inhibit)
        text += " Shutdown will wait a short time instead of being blocked.";
      else
        text += " Shutdown is no longer blocked.";
    }
    set_status_text(text);
    refresh_commit_note();
    if (!get_visible() || m_background) {
      /* 10 minutes with no progress: tell them the install is still running.
       * The inhibitor is still a block. The 30-minute notice is a second one,
       * sent when shutdown stops being blocked. */
      if (!m_stall_notice_sent) {
        m_stall_notice_sent = true;
        Glib::ustring notice = "Still installing — no progress for " + std::to_string(minutes) +
                               " minutes. The install is still running; don't turn off the computer.";
        send_stall_notification(notice);
      }
      if (m_inhibit_relaxed && !m_stall_inhibit_sent) {
        m_stall_inhibit_sent = true;
        send_stall_notification(text);
      }
    }
    return true;
  }
  apply_phase_status();
  return true;
}

void UpdatesWindow::notify_and_leave(const Glib::ustring& body)
{
  m_notification = body;
  if (auto app = get_application()) {
    try {
      auto note = Gio::Notification::create(lcos_updates::kProductName);
      note->set_body(body);
      app->send_notification("lcos-updates-finished", note);
    } catch (const Glib::Error&) {
    }
  }
  release_inhibitors();
  update_logout_warning();
  if (m_app_held) {
    if (auto app = get_application())
      app->release();
    m_app_held = false;
  }
  m_leave_idle.disconnect();
  m_leave_idle = Glib::signal_idle().connect([this]() {
    m_background = false;
    if (auto app = get_application())
      app->quit();
    return false;
  });
}

bool UpdatesWindow::on_key_press_event(GdkEventKey* event)
{
  if (event != nullptr && event->keyval == GDK_KEY_Escape && m_cancel.get_sensitive()) {
    on_cancel_clicked();
    return true;
  }
  return Gtk::ApplicationWindow::on_key_press_event(event);
}

#ifdef LCOS_UPDATES_TEST
void UpdatesWindow::test_confirm_close()
{
  if (m_close_dialog != nullptr)
    m_close_dialog->response(Gtk::RESPONSE_CLOSE);
}

void UpdatesWindow::test_keep_open()
{
  if (m_close_dialog != nullptr)
    m_close_dialog->response(Gtk::RESPONSE_CANCEL);
}

bool UpdatesWindow::buttons_inside_window_for_test() const
{
  int bottom = 0;
  if (!gtk_widget_translate_coordinates(GTK_WIDGET(m_buttons.gobj()), GTK_WIDGET(gobj()), 0,
                                        m_buttons.get_allocated_height(), nullptr, &bottom))
    return false;
  return bottom <= get_allocated_height() + 2;
}

static int x_in_window(const Gtk::Widget& widget, const Gtk::Window& window)
{
  int x = 0;
  int y = 0;
  if (!gtk_widget_translate_coordinates(GTK_WIDGET(widget.gobj()), GTK_WIDGET(window.gobj()), 0, 0, &x, &y))
    return -1;
  return x;
}

int UpdatesWindow::status_text_x_for_test() const
{
  return x_in_window(m_status, *this) - m_status.get_margin_start();
}

int UpdatesWindow::note_x_for_test() const
{
  return x_in_window(m_commit_note, *this);
}

int UpdatesWindow::visible_columns_for_test() const
{
  const auto hadj = m_scroller.get_hadjustment();
  const int page = hadj ? static_cast<int>(hadj->get_page_size()) : m_view.get_allocated_width();
  int visible = 0;
  for (int i = 0; i < static_cast<int>(m_view.get_n_columns()); ++i) {
    const Gtk::TreeViewColumn* column = m_view.get_column(i);
    if (column != nullptr && column->get_width() > 0 && column->get_x_offset() + column->get_width() <= page + 1)
      ++visible;
  }
  return visible;
}

int UpdatesWindow::new_columns_aligned_for_test() const
{
  const Gtk::TreeViewColumn* a = m_new_view.get_column(1);
  const Gtk::TreeViewColumn* b = m_view.get_column(2);
  const Gtk::TreeViewColumn* c = m_new_view.get_column(2);
  const Gtk::TreeViewColumn* d = m_view.get_column(3);
  if (!a || !b || !c || !d)
    return 0;
  return std::abs(a->get_x_offset() - b->get_x_offset()) <= 1 && std::abs(c->get_x_offset() - d->get_x_offset()) <= 1;
}

int UpdatesWindow::buttons_gap_for_test() const
{
  int row_y = 0;
  int x = 0;
  if (!gtk_widget_translate_coordinates(GTK_WIDGET(m_action_row.gobj()), GTK_WIDGET(gobj()), 0, 0, &x, &row_y))
    return -1;
  int bottom = 0;
  for (const Gtk::Widget* child : m_content.get_children()) {
    if (child == &m_action_row || !child->get_visible())
      continue;
    int cy = 0;
    if (gtk_widget_translate_coordinates(GTK_WIDGET(child->gobj()), GTK_WIDGET(gobj()), 0, 0, &x, &cy))
      bottom = std::max(bottom, cy + child->get_allocated_height());
  }
  return row_y - bottom;
}

int UpdatesWindow::button_x_for_test(const Gtk::Widget& widget) const
{
  int x = 0;
  int y = 0;
  if (!gtk_widget_translate_coordinates(GTK_WIDGET(widget.gobj()), GTK_WIDGET(gobj()), 0, 0, &x, &y))
    return -1;
  return x;
}

void UpdatesWindow::test_confirm_restart()
{
  if (m_restart_dialog != nullptr)
    m_restart_dialog->response(Gtk::RESPONSE_OK);
}

void UpdatesWindow::test_cancel_restart()
{
  if (m_restart_dialog != nullptr)
    m_restart_dialog->response(Gtk::RESPONSE_CANCEL);
}

bool UpdatesWindow::restart_default_is_cancel_for_test() const
{
  if (m_restart_dialog == nullptr)
    return false;
  auto* def = dynamic_cast<Gtk::Button*>(m_restart_dialog->get_default_widget());
  return def != nullptr && def->get_label() == "_Don't restart";
}

int UpdatesWindow::package_rows_for_test() const
{
  return static_cast<int>(m_store->children().size());
}

Glib::ustring UpdatesWindow::package_at_row_for_test(int row) const
{
  const auto children = m_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_cols.package];
}

int UpdatesWindow::new_package_rows_for_test() const
{
  if (!m_new_store)
    return 0;
  return static_cast<int>(m_new_store->children().size());
}

Glib::ustring UpdatesWindow::new_package_at_row_for_test(int row) const
{
  if (!m_new_store)
    return {};
  const auto children = m_new_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_new_cols.package];
}

bool UpdatesWindow::new_packages_visible_for_test() const
{
  return m_new_heading.get_visible() && m_new_scroller.get_visible();
}

void UpdatesWindow::test_confirm_new_packages()
{
  if (m_new_dialog != nullptr)
    m_new_dialog->response(Gtk::RESPONSE_OK);
}

void UpdatesWindow::test_cancel_new_packages()
{
  if (m_new_dialog != nullptr)
    m_new_dialog->response(Gtk::RESPONSE_CANCEL);
}

bool UpdatesWindow::new_default_is_cancel_for_test() const
{
  if (m_new_dialog == nullptr)
    return false;
  auto* def = dynamic_cast<Gtk::Button*>(m_new_dialog->get_default_widget());
  return def != nullptr && def->get_label() == "_Don't install";
}

Glib::ustring UpdatesWindow::size_at_row_for_test(int row) const
{
  const auto children = m_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_cols.size];
}

Glib::ustring UpdatesWindow::security_at_row_for_test(int row) const
{
  const auto children = m_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_cols.security];
}

bool UpdatesWindow::columns_fit_for_test() const
{
  const int tree = m_view.get_allocated_width();
  if (tree < 200)
    return false;
  const auto hadj = m_scroller.get_hadjustment();
  if (!hadj || hadj->get_page_size() + 1 < hadj->get_upper())
    return false;
  const int n = m_view.get_n_columns();
  if (n < 5)
    return false;
  for (int i = 0; i < n; ++i) {
    const Gtk::TreeViewColumn* column = m_view.get_column(i);
    if (column == nullptr || column->get_width() <= 0)
      return false;
    if (column->get_x_offset() + column->get_width() > tree + 2)
      return false;
    const auto* cell = dynamic_cast<const Gtk::CellRendererText*>(column->get_first_cell());
    if (cell == nullptr)
      return false;
    if (i == 0) {
      if (cell->property_ellipsize() != Pango::ELLIPSIZE_END)
        return false;
    } else if (i == 1 || i == 2) {
      if (cell->property_ellipsize() != Pango::ELLIPSIZE_MIDDLE || !column->get_resizable())
        return false;
    } else if (cell->property_ellipsize() != Pango::ELLIPSIZE_NONE) {
      return false;
    }
  }
  return true;
}

bool UpdatesWindow::version_columns_ready_for_test() const
{
  for (int index : {1, 2}) {
    const Gtk::TreeViewColumn* column = m_view.get_column(index);
    if (column == nullptr || !column->get_resizable())
      return false;
    const auto* cell = dynamic_cast<const Gtk::CellRendererText*>(column->get_first_cell());
    if (cell == nullptr || cell->property_ellipsize() != Pango::ELLIPSIZE_MIDDLE)
      return false;
  }
  return true;
}

Glib::ustring UpdatesWindow::version_tip_for_test(int row) const
{
  const auto children = m_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_cols.version_tip];
}

Glib::ustring UpdatesWindow::old_version_at_row_for_test(int row) const
{
  const auto children = m_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_cols.old_version];
}

Glib::ustring UpdatesWindow::new_version_at_row_for_test(int row) const
{
  const auto children = m_store->children();
  if (row < 0 || row >= static_cast<int>(children.size()))
    return {};
  return (*children[static_cast<std::size_t>(row)])[m_cols.new_version];
}

bool UpdatesWindow::ask_default_is_cancel_for_test() const
{
  if (m_close_dialog == nullptr)
    return false;
  auto* def = dynamic_cast<Gtk::Button*>(m_close_dialog->get_default_widget());
  if (def == nullptr)
    return false;
  const Glib::ustring label = def->get_label();
  return label == "_Keep installing" || label == "_Keep open";
}
#endif

#ifdef LCOS_UPDATES_TEST
std::vector<std::string> UpdatesWindow::button_order_for_test(bool visible_only) const
{
  std::vector<std::string> out;
  for (const Gtk::Widget* child : m_buttons.get_children()) {
    if (visible_only && !child->get_visible())
      continue;
    const auto* button = dynamic_cast<const Gtk::Button*>(child);
    if (button != nullptr)
      out.push_back(button->get_label());
  }
  return out;
}
#endif

/* 0.9.5-4: a background notification still mentions a pending restart. */
Glib::ustring UpdatesWindow::notification_body() const
{
  Glib::ustring body = m_status.get_text();
  if (m_restart_note.get_visible() && !m_restart_note.get_text().empty())
    body += "\n" + m_restart_note.get_text();
  return body;
}

#ifdef LCOS_UPDATES_TEST
/* Shown, laid out with real height inside the window, and not inside the
 * status scroller (which can hide lines below its 160px cap). */
bool UpdatesWindow::restart_note_visible_for_test() const
{
  if (!m_restart_note.get_visible() || !m_restart_note.get_mapped() || m_restart_note.get_text().empty())
    return false;
  if (m_restart_note.is_ancestor(const_cast<Gtk::ScrolledWindow&>(m_status_scroll)))
    return false;
  const int h = m_restart_note.get_allocated_height();
  int x = 0;
  int y = 0;
  if (!gtk_widget_translate_coordinates(GTK_WIDGET(m_restart_note.gobj()), GTK_WIDGET(gobj()), 0, 0, &x, &y))
    return false;
  return h > 0 && y >= 0 && y + h <= get_allocated_height();
}
#endif
