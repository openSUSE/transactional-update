# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: Copyright SUSE LLC

setup() {
	cd "$( dirname "$BATS_TEST_FILENAME" )"
	totest="../sbin/transactional-update.in"

	testdir="$(mktemp -d)"
	export TU_NEEDS_RESTARTING_FILE="${testdir}/reboot-needed"
	export TU_LOGFILE="${testdir}/transactional-update.log"
	export TU_TMP_STATE_FILE="${testdir}/transactional-update.state"
	export TU_LOCKFILE="${testdir}/transactional-update.pid"
}

teardown() {
	rm -rf "${testdir}"
}

@test "pkg install --dry-run is rejected without side effects" {
	run "${totest}" pkg install --dry-run hello

	echo "# ${output}"
	[ "${status}" -eq 1 ]
	[[ "${output}" == *"You cannot set '--dry-run'"* ]]
	[ ! -e "${TU_NEEDS_RESTARTING_FILE}" ]
	[ ! -e "${TU_LOCKFILE}" ]
}

@test "pkg install -D is rejected without side effects" {
	run "${totest}" pkg install -D hello

	echo "# ${output}"
	[ "${status}" -eq 1 ]
	[[ "${output}" == *"You cannot set '--dry-run'"* ]]
	[ ! -e "${TU_NEEDS_RESTARTING_FILE}" ]
	[ ! -e "${TU_LOCKFILE}" ]
}
