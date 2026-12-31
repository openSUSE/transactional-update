# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: Copyright SUSE LLC

LOG_DRIVER = env AM_TAP_AWK='$(AWK)' $(SHELL) $(top_srcdir)/tap-driver.sh
LOG_DRIVER_FLAGS = -- bats --tap --output

TESTS = dry_run.bats etc_changes.bats tukit.bats

EXTRA_DIST = $(TESTS)
