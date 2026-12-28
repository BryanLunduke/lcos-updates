/* lcos-updates — GTK3 window (never runs as root).
 * Copyright (C) 2026 LCOS
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef LCOS_UPDATES_WINDOW_HPP
#define LCOS_UPDATES_WINDOW_HPP

#include "apt-parse.hpp"

#include <gtkmm.h>
#include <string>
#include <vector>

namespace lcos_updates {
constexpr const char* kVersion = "1.1.0";
constexpr const char* kProductName = "LCOS Updates";
constexpr const char* kAppId = "org.lunduke.LcosUpdates";
/* The app's own icon: data/icons/hicolor/{32x32,48x48,128x128,256x256}/apps/
 * org.lunduke.LcosUpdates.png, installed into the hicolor theme. Used by the
 * window, the default window icon and the About dialog. */
constexpr const char* kIconName = "org.lunduke.LcosUpdates";
}  // namespace lcos_updates

class UpdatesWindow : public Gtk::ApplicationWindow {
public:
  explicit UpdatesWindow(bool check_on_start);
  ~UpdatesWindow() override;

  /* Start a check for this launch. A later call is not implied by an earlier one. */
  void request_check();

  /* True while a committed install is finishing with the window hidden. */
  bool retains_background_job() const { return m_background; }

#ifdef LCOS_UPDATES_TEST
  Glib::ustring status_text_for_test() const { return m_status.get_text(); }
  bool progress_visible_for_test() const { return m_progress.get_visible(); }
  bool cancel_sensitive_for_test() const { return m_cancel.get_sensitive(); }
  bool check_sensitive_for_test() const { return m_check.get_sensitive(); }
  bool install_sensitive_for_test() const { return m_install.get_sensitive(); }
  void test_click_check() { on_check_clicked(); }
  void test_click_install() { on_install_clicked(); }
  void test_click_repair() { on_repair_clicked(); }
  void test_click_cleanup() { on_cleanup_clicked(); }
  Gtk::MessageDialog* cleanup_dialog_for_test() const { return m_cleanup_dialog; }
  void test_respond_cleanup(int response)
  {
    if (m_cleanup_dialog != nullptr)
      m_cleanup_dialog->response(response);
  }
  bool repair_visible_for_test() const { return m_repair.get_visible(); }
  bool cleanup_visible_for_test() const { return m_cleanup.get_visible() && m_cleanup.get_sensitive(); }
  const std::vector<std::string>& unused_for_test() const { return m_unused; }
  bool repair_sensitive_for_test() const { return m_repair.get_sensitive(); }
  bool repair_is_default_for_test() const { return get_default_widget() == &m_repair; }
  void test_click_cancel() { on_cancel_clicked(); }
  void test_quit() { on_quit(); }
  void test_confirm_close();
  Glib::ustring check_label_for_test() const { return m_check.get_label(); }
  Glib::ustring install_label_for_test() const { return m_install.get_label(); }
  Glib::ustring cancel_label_for_test() const { return m_cancel.get_label(); }
  bool button_mnemonics_for_test() const
  {
    return m_check.get_use_underline() && m_install.get_use_underline() &&
           m_cancel.get_use_underline() && m_restart.get_use_underline();
  }
  bool cancel_is_default_for_test() const { return get_default_widget() == &m_cancel; }
  bool install_is_default_for_test() const { return get_default_widget() == &m_install; }
  bool check_is_default_for_test() const { return get_default_widget() == &m_check; }
  bool restart_is_default_for_test() const { return get_default_widget() == &m_restart; }
  int button_x_for_test(const Gtk::Widget& widget) const;
  /* 0.9.5-3: button labels in action-area order (all, or only visible). */
  std::vector<std::string> button_order_for_test(bool visible_only) const;
  std::vector<Gtk::Widget*> button_widgets_for_test() { return m_buttons.get_children(); }
  int check_x_for_test() const { return button_x_for_test(m_check); }
  int install_x_for_test() const { return button_x_for_test(m_install); }
  int restart_x_for_test() const { return button_x_for_test(m_restart); }
  bool restart_visible_for_test() const { return m_restart.get_visible(); }
  bool restart_sensitive_for_test() const { return m_restart.get_sensitive(); }
  Glib::ustring restart_label_for_test() const { return m_restart.get_label(); }
  void test_click_restart() { on_restart_clicked(); }
  void test_confirm_restart();
  void test_cancel_restart();
  bool restart_default_is_cancel_for_test() const;
  int package_rows_for_test() const;
  Glib::ustring package_at_row_for_test(int row) const;
  int new_package_rows_for_test() const;
  Glib::ustring new_package_at_row_for_test(int row) const;
  bool new_packages_visible_for_test() const;
  void test_confirm_new_packages();
  void test_cancel_new_packages();
  bool new_dialog_up_for_test() const { return m_new_dialog != nullptr; }
  Glib::ustring new_primary_for_test() const { return m_new_primary; }
  Glib::ustring new_secondary_for_test() const { return m_new_secondary; }
  bool new_default_is_cancel_for_test() const;
  Glib::ustring size_at_row_for_test(int row) const;
  Glib::ustring security_at_row_for_test(int row) const;
  bool columns_fit_for_test() const;
  int column_count_for_test() const { return m_view.get_n_columns(); }
  bool ask_default_is_cancel_for_test() const;
  bool status_selectable_for_test() const { return m_status.get_selectable(); }
  bool status_can_focus_for_test() const { return m_status.get_can_focus(); }
  bool status_has_selection_for_test() const
  {
    int start = 0;
    int end = 0;
    return m_status.get_selection_bounds(start, end);
  }
  bool status_has_focus_for_test() const { return m_status.has_focus(); }
  bool version_columns_ready_for_test() const;
  Glib::ustring version_tip_for_test(int row) const;
  Glib::ustring old_version_at_row_for_test(int row) const;
  Glib::ustring new_version_at_row_for_test(int row) const;
  Glib::ustring restart_primary_for_test() const { return m_restart_primary; }
  Glib::ustring restart_secondary_for_test() const { return m_restart_secondary; }
  /* 0.9.5-4: the restart-marker notice line. */
  Glib::ustring restart_note_for_test() const { return m_restart_note.get_text(); }
  bool restart_note_visible_for_test() const;
  bool status_overflows_for_test() const { return m_status.get_allocated_height() > m_status_scroll.get_allocated_height(); }
  Glib::ustring notification_text_for_test() const { return m_notification; }
  bool background_for_test() const { return m_background; }
  bool closing_for_test() const { return m_closing; }
  Glib::ustring inhibit_mode_for_test() const { return m_inhibit_mode; }
  int stall_notifications_for_test() const { return m_stall_notifications; }
  double progress_fraction_for_test() const { return m_progress.get_fraction(); }
  Glib::ustring progress_text_for_test() const { return m_progress.get_text(); }
  void test_keep_open();
  bool warning_visible_for_test() const { return m_warning.get_visible(); }
  Glib::ustring warning_text_for_test() const { return m_warning.get_text(); }
  Glib::ustring commit_note_for_test() const { return m_commit_note.get_text(); }
  bool commit_note_visible_for_test() const { return m_commit_note.get_visible(); }
  Glib::ustring close_primary_for_test() const { return m_close_primary; }
  Glib::ustring close_secondary_for_test() const { return m_close_secondary; }
  int allocated_height_for_test() const { return get_allocated_height(); }
  int allocated_width_for_test() const { return get_allocated_width(); }
  bool buttons_inside_window_for_test() const;
  /* 0.9.7-2 layout invariants. */
  int status_text_x_for_test() const;
  int note_x_for_test() const;
  int progress_height_for_test() const { return m_progress.get_allocated_height(); }
  int visible_columns_for_test() const;
  int new_columns_aligned_for_test() const;
  int buttons_gap_for_test() const;
  int status_cap_for_test() const { return status_cap(); }
  int status_scroll_height_for_test() const { return m_status_scroll.get_allocated_height(); }
  bool status_framed_for_test() const { return m_status_scroll.get_shadow_type() == Gtk::SHADOW_IN; }
#endif

protected:
  void on_check_clicked();
  void on_install_clicked();
  void on_repair_clicked();
  void on_cleanup_clicked();
  void offer_cleanup(const std::vector<std::string>& unused);
  void on_about();
  bool on_delete_event(GdkEventAny* event) override;
  bool on_key_press_event(GdkEventKey* event) override;

private:
  enum class Job { None, Check, Install, Repair, Cleanup };
  /* Install and Repair both run dpkg as root and cannot be cancelled once dpkg starts. */
  bool installing() const { return m_job == Job::Install || m_job == Job::Repair || m_job == Job::Cleanup; }

  void set_busy(bool busy, const Glib::ustring& status);
  void set_idle_status(const Glib::ustring& status);
  void start_helper(const std::vector<std::string>& helper_args, Job job, int timeout_ms);
  /* Close the cancel pipe and, before authentication, signal pkexec.
   * Does not walk /proc and does not sleep. The child watch finishes the job. */
  void request_stop();
  void finish_job();
  void release_job_io();
  void maybe_rearm_job_timeout();
  void maybe_note_dpkg();
  void show_timeout_message(Job job, bool helper_ready);
  void use_check_as_default();
  void use_install_as_default();
  bool on_check_idle();
  bool on_stdout(Glib::IOCondition cond);
  bool on_stderr(Glib::IOCondition cond);
  bool on_timeout();
  bool on_stop_retry();
  bool on_pulse_tick();
  void on_child_exited(Glib::Pid pid, int wait_status);
  void apply_check_result(const SimulateResult& result, int wait_status);
  void apply_install_result(const SimulateResult& result, int wait_status);
  void apply_repair_result(const SimulateResult& result, int wait_status);
  void apply_cleanup_result(const SimulateResult& result, int wait_status);
  /* Shows Repair when an error says the package system is left broken. */
  void refresh_rows_after_failure();
  void offer_repair_for(const SimulateResult& result);
  void show_packages(const std::vector<PackageUpgrade>& packages);
  void show_new_packages(const std::vector<PackageUpgrade>& packages);
  void show_package_list();
  void hide_package_list();
  void fit_height();
  int height_limit() const;
  /* True when a list cap changed and the fit must run again. */
  bool fit_lists_to_screen();
  void queue_fit();
  void run_queued_fit();
  void apply_status_height();
  bool settle_fit();
  Gtk::PolicyType m_status_policy = Gtk::POLICY_EXTERNAL;
  int m_status_height = -1;
  bool m_fit_queued = false;
  /* 0.9.7-2: the status text changed since the last allocation, so a new
   * wrapped height should refit the window (a rewrap from a user resize does not). */
  bool m_status_changed = false;
  bool m_fit_nudged = false;
  /* Last width this window asked for; a wider allocation means the user widened it. */
  int m_requested_width = 0;
  /* Widest width asked for that the window has not settled at yet: an
   * allocation up to this is still ours (a resize in flight), not the user's. */
  int m_pending_width = 0;
  /* 0.9.7-2 (UL-6): natural height at the last fit. A text change refits only
   * if it changes this (a line wraps or unwraps), never on a user resize. */
  int m_fit_nat_h = 0;
  /* Round 2 QA (M2-1): the main list cap chosen by show_package_list. */
  int m_list_cap_base = 420;
  bool m_content_check_queued = false;
  void queue_content_check();
  void check_content_height();
  int status_cap() const;
  void start_reviewed_install();
  void confirm_new_packages();
  void on_cancel_clicked();
  void on_quit();
  /* True when the window should hide now. False when a close dialog is up. */
  bool prepare_close();
  void show_close_dialog();
  void show_download_dialog();
  bool install_downloading() const;
  void apply_button_order();
  void on_restart_clicked();
  void spawn_reboot();
  void tune_column(int index, int width, bool expand, Pango::EllipsizeMode ellipsize, bool resizable);
  void sync_new_columns();
  void tune_column(Gtk::TreeView& view, int index, int width, bool expand, Pango::EllipsizeMode ellipsize,
                   bool resizable);
  bool on_view_tooltip(int x, int y, bool keyboard_tooltip, const Glib::RefPtr<Gtk::Tooltip>& tooltip);
  void set_status_text(const Glib::ustring& status);
  void append_stdout(const char* data, std::size_t n);
  void append_stderr(const char* data, std::size_t n);
  std::string stderr_text() const;
  void show_job_progress();
  void arm_job_timeout();
  void acquire_inhibitors(const Glib::ustring& reason);
  void release_inhibitors();
  void update_logout_warning();
  void apply_phase_status();
  void note_helper_activity();
  void notify_and_leave(const Glib::ustring& body);
  void use_cancel_as_default();
  void present_outcome(const JobOutcome& outcome, const std::vector<PackageUpgrade>& packages,
                       const std::vector<PackageUpgrade>& new_packages);
  /* 0.9.5-2: shows Restart. make_default is the post-install behaviour; a
   * restart that only comes from the system's marker does not take Enter. */
  void show_restart(bool make_default);
  /* 0.9.5-2/-4: when /var/run/reboot-required exists and Restart is not
   * shown yet, show the notice in its own label and show Restart. */
  void offer_restart_for_marker();
  void hide_restart_note();
  Glib::ustring notification_body() const;
  bool on_phase_tick();
  void relax_logind_inhibitor();
  void send_stall_notification(const Glib::ustring& body);
  void arm_phase_timer();
  Glib::ustring phase_age_suffix() const;
  void refresh_commit_note();

  Gtk::Box m_vbox{Gtk::ORIENTATION_VERTICAL, 0};
  Gtk::MenuBar m_menubar;
  Gtk::Box m_content{Gtk::ORIENTATION_VERTICAL, 6};
  Gtk::Box m_status_row{Gtk::ORIENTATION_HORIZONTAL, 6};
  /* 0.9.7-2: spinner at the start of the button row, buttons at the end, so
   * the status text keeps one left edge whether or not a job is running. */
  Gtk::Box m_action_row{Gtk::ORIENTATION_HORIZONTAL, 6};
  Gtk::Spinner m_spinner;
  Gtk::ScrolledWindow m_status_scroll;
  Gtk::Label m_status;
  Gtk::Label m_commit_note;
  Gtk::Label m_restart_note;
  Gtk::Label m_warning;
  Gtk::ProgressBar m_progress;
  Gtk::ScrolledWindow m_scroller;
  Gtk::TreeView m_view;
  Gtk::ButtonBox m_buttons{Gtk::ORIENTATION_HORIZONTAL};
  Gtk::Button m_cancel{"_Cancel", true};
  Gtk::Button m_check{"_Check for updates", true};
  Gtk::Button m_install{"_Install updates", true};
  Gtk::Button m_restart{"_Restart", true};
  Gtk::Button m_repair{"_Repair", true};
  /* Round 15 (U-2): apt-get autoremove, only after a confirmation. */
  Gtk::Button m_cleanup{"Remove _Unused Packages", true};
  std::vector<std::string> m_unused;
  /* An install in this session asked for a restart; a cleanup keeps offering it. */
  bool m_restart_pending = false;
  Gtk::MessageDialog* m_cleanup_dialog = nullptr;

  class ModelColumns : public Gtk::TreeModel::ColumnRecord {
  public:
    ModelColumns()
    {
      add(package);
      add(old_version);
      add(new_version);
      add(version_tip);
      add(size);
      add(security);
    }
    Gtk::TreeModelColumn<Glib::ustring> package;
    Gtk::TreeModelColumn<Glib::ustring> old_version;
    Gtk::TreeModelColumn<Glib::ustring> new_version;
    Gtk::TreeModelColumn<Glib::ustring> version_tip;
    Gtk::TreeModelColumn<Glib::ustring> size;
    Gtk::TreeModelColumn<Glib::ustring> security;
  };

  class NewColumns : public Gtk::TreeModel::ColumnRecord {
  public:
    NewColumns()
    {
      add(package);
      add(version);
      add(size);
    }
    Gtk::TreeModelColumn<Glib::ustring> package;
    Gtk::TreeModelColumn<Glib::ustring> version;
    Gtk::TreeModelColumn<Glib::ustring> size;
  };
  /* Round 12 (U-1): reviewed packages that may ask setup questions. */
  std::vector<std::string> m_debconf_pkgs;

  ModelColumns m_cols;
  Glib::RefPtr<Gtk::ListStore> m_store;
  NewColumns m_new_cols;
  Glib::RefPtr<Gtk::ListStore> m_new_store;
  Gtk::Label m_new_heading;
  Gtk::ScrolledWindow m_new_scroller;
  Gtk::TreeView m_new_view;

  Job m_job = Job::None;
  Glib::Pid m_pid = 0;
  bool m_have_pid = false;
  int m_out_fd = -1;
  int m_err_fd = -1;
  Glib::RefPtr<Glib::IOChannel> m_out_ch;
  Glib::RefPtr<Glib::IOChannel> m_err_ch;
  sigc::connection m_out_watch;
  sigc::connection m_err_watch;
  sigc::connection m_child_watch;
  sigc::connection m_timeout;
  sigc::connection m_pulse;
  sigc::connection m_retry;
  sigc::connection m_check_idle;
  sigc::connection m_leave_idle;
  sigc::connection m_phase_timer;
  std::string m_stdout;
  std::string m_stderr;
  CaptureBuf m_out_cap;
  std::string m_markers;
  std::string m_err_partial;
  std::string m_stderr_first_error;
  int m_cancel_fd = -1;
  bool m_helper_ready = false;
  bool m_dpkg_started = false;
  /* Latched the first time this install's dpkg starts. Cancel stays off. */
  bool m_install_committed = false;
  bool m_leave_helper_running = false;
  bool m_background = false;
  bool m_app_held = false;
  int m_logind_fd = -1;
  guint m_inhibit_cookie = 0;
  bool m_check_queued = false;
  bool m_check_after_job = false;
  bool m_stop_was_timeout = false;
  bool m_closing = false;
  bool m_stopping = false;
  bool m_inhibit_relaxed = false;
  bool m_stall_notice_sent = false;
  bool m_stall_inhibit_sent = false;
  bool m_delay_inhibit = false;
  int m_stall_notifications = 0;
  int m_progress_percent = -1;
  std::string m_inhibit_mode;
  gint64 m_phase_mark_us = 0;
  gint64 m_progress_mark_us = 0;
  Job m_stopped_job = Job::None;
  unsigned m_spawn_gen = 0;
  unsigned m_retry_gen = 0;
  Glib::Pid m_retry_pid = 0;
  Gtk::MessageDialog* m_close_dialog = nullptr;
  Gtk::MessageDialog* m_restart_dialog = nullptr;
  Gtk::MessageDialog* m_new_dialog = nullptr;
  Glib::ustring m_new_primary;
  Glib::ustring m_new_secondary;
  bool m_ask_download = false;
  bool m_download_stop_hides = false;
  Glib::ustring m_close_primary;
  Glib::ustring m_close_secondary;
  Glib::ustring m_restart_primary;
  Glib::ustring m_restart_secondary;
  sigc::connection m_reboot_watch;
  int m_reboot_err_fd = -1;
  Glib::ustring m_notification;
  Glib::ustring m_phase;
  Glib::ustring m_progress_line;
};

#endif
