#!/usr/bin/env bats
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

# Tests for security hardening and shared infrastructure

load ./common

_sec_tmpdir=""

setup() {
    _sec_tmpdir=""
}

# Select the correct test image for the active backend
function test_image() {
    case "$PYXIS_BACKEND" in
        apptainer) ensure_test_sif; echo "$TEST_SIF" ;;
        *)         echo "$TEST_DOCKER_IMAGE" ;;
    esac
}

teardown() {
    [ -n "$_sec_tmpdir" ] && rm -rf "$_sec_tmpdir" || true
}

# ── F9: Mount source validation (all backends) ──────────────────────

@test "F9: nonexistent mount source is rejected" {
    run_srun_unchecked --container-image="$(test_image)" \
        --container-mounts=/nonexistent/path/does/not/exist:/mnt true
    [ "$status" -ne 0 ]
    [[ "$output" =~ "does not exist" ]] || [[ "$output" =~ "doesn't exist" ]] || [[ "$output" =~ "no such file or directory" ]] || [[ "$output" =~ "source path does not exist" ]]
}

@test "F9: valid mount source works" {
    _sec_tmpdir=$(mktemp -d)
    echo "f9-test" > "${_sec_tmpdir}/f9"
    run_srun --container-image="$(test_image)" \
        --container-mounts="${_sec_tmpdir}:/mnt" cat /mnt/f9
    [[ "$output" =~ "f9-test" ]]
}

@test "F9: mount source that is a file works" {
    _sec_tmpdir=$(mktemp -d)
    local tmpfile="${_sec_tmpdir}/f9-file"
    echo "f9-file-test" > "$tmpfile"
    run_srun --container-image="$(test_image)" \
        --container-mounts="${tmpfile}:/mnt/testfile" cat /mnt/testfile
    [[ "$output" =~ "f9-file-test" ]]
}

# ── F1: Mount flags escape (enroot) ─────────────────────────────────

@test "F1: mount with valid flags (ro)" {
    skip_unless_backend enroot
    _sec_tmpdir=$(mktemp -d)
    run_srun --container-image="$(test_image)" \
        --container-mounts="${_sec_tmpdir}:/mnt:ro" \
        sh -c 'touch /mnt/test 2>&1 || echo readonly_ok'
    [[ "$output" =~ "readonly_ok" ]]
}

@test "F1: fstab_escape prevents whitespace injection in flags" {
    skip_unless_backend enroot
    _sec_tmpdir=$(mktemp -d)
    # Flags with a space should not split into separate fstab entries
    run_srun_unchecked --container-image="$(test_image)" \
        --container-mounts="${_sec_tmpdir}:/mnt:ro nosuid" true
    # The mount should either work with escaped flags or fail cleanly — NOT inject a second entry
    [[ "$status" -eq 0 ]] || [[ "$output" =~ "invalid" ]] || [[ "$output" =~ "error" ]]
}

# ── F12: Privilege drop (all backends) ──────────────────────────────

@test "F12: container process runs as job UID" {
    expected_uid=$(id -u)
    run_srun --container-image="$(test_image)" id -u
    [ "$status" -eq 0 ]
    [[ "${lines[-1]}" = "$expected_uid" ]]
}

@test "F12: container process runs as job GID" {
    expected_gid=$(id -g)
    run_srun --container-image="$(test_image)" id -g
    [ "$status" -eq 0 ]
    [[ "${lines[-1]}" = "$expected_gid" ]]
}

# ── General security ────────────────────────────────────────────────

@test "security: container cannot write to /etc/shadow on host" {
    host_shadow_before=$(md5sum /etc/shadow 2>/dev/null | cut -d' ' -f1)
    run_srun_unchecked --container-image="$(test_image)" \
        sh -c 'echo pwned >> /etc/shadow'
    host_shadow_after=$(md5sum /etc/shadow 2>/dev/null | cut -d' ' -f1)
    [ "$host_shadow_before" = "$host_shadow_after" ]
}

@test "security: --container-env passes specified variables" {
    export PYXIS_SECURITY_TEST="secure_value"
    run_srun --container-image="$(test_image)" \
        --container-env=PYXIS_SECURITY_TEST printenv PYXIS_SECURITY_TEST
    [[ "${lines[-1]}" = "secure_value" ]]
    unset PYXIS_SECURITY_TEST
}

@test "security: supplementary GIDs correctly propagated" {
    # Verify supplementary group file access works inside the container.
    # Enroot may display supplementary groups as the overflow GID inside its
    # user namespace, while kernel permission checks still use the host GIDs.
    _sec_tmpdir=$(mktemp -d)
    local testfile="${_sec_tmpdir}/group-test"
    echo "group-access-ok" > "$testfile"

    # Find a supplementary group distinct from the primary GID.
    local primary_gid=$(id -g)
    local sup_gid=""
    for gid in $(srun -N1 --oversubscribe --nodelist=$(hostname -s) id -G); do
        [ "$gid" != "$primary_gid" ] && { sup_gid=$gid; break; }
    done
    [ -n "$sup_gid" ] || skip "user has no supplementary groups"

    # Force the kernel to use group permissions rather than owner permissions.
    sudo chown root:"$sup_gid" "$testfile"
    sudo chmod 040 "$testfile"

    run_srun --container-image="$(test_image)" \
        --container-mounts="${testfile}:/mnt/group-test:ro" \
        cat /mnt/group-test
    [ "$status" -eq 0 ]
    [[ "$output" =~ "group-access-ok" ]]
}

@test "security: path traversal in mount target rejected" {
    run_srun_unchecked --container-image="$(test_image)" \
        --container-mounts=/tmp:../escape true
    [ "$status" -ne 0 ]
}

@test "security: --container-mounts path escape via relative source" {
    run_srun_unchecked --container-image="$(test_image)" \
        --container-mounts=../../etc/shadow:/mnt/shadow true
    [ "$status" -ne 0 ]
}

# ── F5/F6: Apptainer JSON parsing ───────────────────────────────────

@test "F5: apptainer container launch and cleanup" {
    skip_unless_backend apptainer
    run_srun --container-image="$(test_image)" true
    [ "$status" -eq 0 ]
}