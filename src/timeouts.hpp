/* Shared check/install deadlines for the GUI and the privileged helper.
 * Copyright (C) 2026 LCOS
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Each apt-get run has an idle limit and a hard cap. The idle limit restarts
 * whenever apt writes output, so a slow mirror that is still transferring is
 * not killed at a fixed clock. The hard cap does not restart. The GUI must
 * wait at least as long as the hard caps added together, or it will kill a
 * check that is still inside the helper's own budget.
 *
 * The password dialog uses kAuthTimeoutSec, not the apt budget. The apt
 * budgets start when the helper announces HELPER_READY.
 */

#ifndef LCOS_UPDATES_TIMEOUTS_HPP
#define LCOS_UPDATES_TIMEOUTS_HPP

constexpr int kAuthTimeoutSec = 90;

constexpr int kUpdateIdleSec = 180;
constexpr int kUpdateHardCapSec = 900;
constexpr int kSimulateIdleSec = 180;
constexpr int kSimulateHardCapSec = 300;
constexpr int kUpgradeIdleSec = 300;
constexpr int kUpgradeHardCapSec = 7200;

/* After dpkg has started unpacking or configuring, the helper does not kill
 * apt on the idle clock or the hard cap. The window instead counts the
 * current phase and, with no apt or dpkg progress, says the install is still
 * running. A longer stall downgrades the shutdown inhibitor. */
constexpr int kStallNoticeSec = 10 * 60;
constexpr int kStallInhibitSec = 30 * 60;

/* Kept-back classification is its own pre-dpkg phase. Each probe is short.
 * The whole pass stops at kKeptClassifySec, and names still waiting are left
 * unclassified instead of being called extra packages. */
constexpr int kKeptProbeIdleSec = 20;
constexpr int kKeptProbeHardSec = 30;
constexpr int kKeptClassifySec = 120;

/* apt-get --print-uris upgrade prints the download size and does not install. */
constexpr int kDownloadSizeIdleSec = 30;
constexpr int kDownloadSizeHardSec = 60;

/* Names kept for the GUI backstop, which must cover the helper hard caps
 * plus kept-back classification and the download-size request. */
constexpr int kUpdateTimeoutSec = kUpdateHardCapSec;
constexpr int kSimulateTimeoutSec = kSimulateHardCapSec;
constexpr int kUpgradeTimeoutSec = kUpgradeHardCapSec;
constexpr int kGuiTimeoutMarginSec = 30;

/* Round 1 QA (L1): the remaining helper sub-phases, each with its own hard
 * cap. apt-cache show, the template download, --print-uris, each
 * dpkg-deb --info, and the download-size request share kDownloadSizeHardSec.
 * grub-probe and debconf-set-selections each use the short-tool cap. */
constexpr int kShortToolHardSec = 60;

/* note_debconf() looks for templates in at most this many new packages. */
constexpr int kTemplateProbeMax = 40;

/* Check, note_debconf(result, true): apt-cache show, then for the new
 * packages not already known to use debconf, one download-only install, one
 * --print-uris pass, and one dpkg-deb --info per package. */
constexpr int kDebconfInspectHardSec =
    kDownloadSizeHardSec + kDownloadSizeHardSec + kDownloadSizeHardSec +
    kTemplateProbeMax * kDownloadSizeHardSec;

/* Check, simulate_unused(): apt-get -s autoremove uses the simulate cap. */
constexpr int kUnusedSimulateHardSec = kSimulateHardCapSec;

/* Install, note_debconf(sim, false): apt-cache show only; no deb inspection. */
constexpr int kDebconfNoteHardSec = kDownloadSizeHardSec;

/* Install, prepare_grub_pc(): grub-probe, then debconf-set-selections. */
constexpr int kGrubPcPrepHardSec = 2 * kShortToolHardSec;

/* Check: update, simulate, kept-back classification, download size,
 * debconf inspection, and the unused-package simulation. */
constexpr int kCheckTimeoutSec = kUpdateTimeoutSec + kSimulateTimeoutSec + kKeptClassifySec +
                                 kDownloadSizeHardSec + kDebconfInspectHardSec +
                                 kUnusedSimulateHardSec + kGuiTimeoutMarginSec;

/* Install, simulate_unused() and clean_archive_cache() after the install:
 * apt-get -s autoremove and apt-get clean, each on the simulate cap. */
constexpr int kArchiveCleanHardSec = kSimulateHardCapSec;

/* Install, worst path: the lists still match the check but the kept-back set
 * does not, so the first simulation is followed by a refresh and a second
 * simulation. Then kept-back classification, the debconf note, grub-pc
 * preparation, and the install itself. After a successful install the helper
 * still classifies kept-back packages, cleans the archive cache, and
 * simulates unused packages before it reports. Once dpkg has started the GUI
 * stops the kill clock, but an install that configures nothing never starts
 * dpkg, so those post-install phases are counted too. The lists-changed path
 * skips the first simulation, so it is shorter. */
constexpr int kInstallTimeoutSec = kSimulateTimeoutSec + kUpdateTimeoutSec + kSimulateTimeoutSec +
                                   kKeptClassifySec + kDebconfNoteHardSec + kGrubPcPrepHardSec +
                                   kUpgradeTimeoutSec + kKeptClassifySec + kArchiveCleanHardSec +
                                   kUnusedSimulateHardSec + kGuiTimeoutMarginSec;

/* Polite SIGTERM window before SIGKILL of apt and its descendants.
 * Not used once a configuring dpkg is in the tree. A grace of 0 must not sleep. */
constexpr int kTermGraceMs = 2000;

#endif
