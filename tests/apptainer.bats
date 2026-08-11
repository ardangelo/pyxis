#!/usr/bin/env bats
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

load ./common

setup_file() {
    ensure_test_sif
}

_apt_tmpdir=""

setup() {
    _apt_tmpdir=""
    container_cleanup apptainer-test || true
}

teardown() {
    [ -n "$_apt_tmpdir" ] && rm -rf "$_apt_tmpdir" || true
    container_cleanup apptainer-test || true
}

@test "apptainer: launch from SIF image" {
    skip_unless_backend apptainer
    run_srun --container-image="$TEST_SIF" cat /etc/os-release
    [[ "$output" =~ "Alpine Linux" ]]
}

@test "apptainer: docker:// URI rejected with helpful error" {
    skip_unless_backend apptainer
    run_srun_unchecked --container-image="docker://alpine:latest" true
    [ "$status" -ne 0 ]
    [[ "$output" =~ "not found" ]] || [[ "$output" =~ "SIF file" ]]
}

@test "apptainer: container runs as job user" {
    skip_unless_backend apptainer
    expected_uid=$(id -u)
    run_srun --container-image="$TEST_SIF" id -u
    [[ "${lines[-1]}" = "$expected_uid" ]]
}

@test "apptainer: bind mounts" {
    skip_unless_backend apptainer
    _apt_tmpdir=$(mktemp -d)
    echo "apptainer-mount-test" > "${_apt_tmpdir}/testfile"
    run_srun --container-image="$TEST_SIF" \
        --container-mounts="${_apt_tmpdir}:/mnt" cat /mnt/testfile
    [[ "$output" =~ "apptainer-mount-test" ]]
}

@test "apptainer: environment variables passthrough" {
    skip_unless_backend apptainer
    export PYXIS_TEST_VAR="hello_apptainer"
    run_srun --container-image="$TEST_SIF" \
        --container-env=PYXIS_TEST_VAR printenv PYXIS_TEST_VAR
    [[ "${lines[-1]}" = "hello_apptainer" ]]
    unset PYXIS_TEST_VAR
}

@test "apptainer: named container" {
    skip_unless_backend apptainer
    run_srun --container-image="$TEST_SIF" \
        --container-name=apptainer-test true
}

@test "apptainer: attach to pre-existing named instance" {
    skip_unless_backend apptainer
    run srun apptainer instance start --bind /proc:/proc \
        "$TEST_SIF" pyxis_apptainer-test
    [ "$status" -eq 0 ]
    run_srun --container-name=apptainer-test true
}

@test "apptainer: instance cleanup on job exit" {
    skip_unless_backend apptainer
    run_srun --container-image="$TEST_SIF" true
    run_srun --container-image="$TEST_SIF" true
    # Verify no leftover instances from previous runs
    run srun apptainer instance list -j 2>/dev/null
    [[ ! "$output" =~ "pyxis_" ]] || [[ "$output" =~ '"instances":null' ]] || [[ "$output" =~ '"instances":[]' ]]
}

@test "apptainer: read-only mode" {
    skip_unless_backend apptainer
    run_srun_unchecked --container-image="$TEST_SIF" \
        --container-readonly sh -c 'touch /testfile 2>&1'
    [ "$status" -ne 0 ]
}

@test "apptainer: nonexistent SIF path produces clean error" {
    skip_unless_backend apptainer
    run_srun_unchecked --container-image=/nonexistent/fake.sif true
    [ "$status" -ne 0 ]
    [[ "$output" =~ "not found" ]] || [[ "$output" =~ "No such file" ]]
}

@test "apptainer: --container-workdir sets correct CWD" {
    skip_unless_backend apptainer
    run_srun --container-image="$TEST_SIF" \
        --container-workdir=/tmp pwd
    [[ "${lines[-1]}" = "/tmp" ]]
}

@test "apptainer: multiple comma-separated mounts" {
    skip_unless_backend apptainer
    local mnt1 mnt2
    mnt1=$(mktemp -d)
    mnt2=$(mktemp -d)
    echo "file-from-mnt1" > "${mnt1}/f1.txt"
    echo "file-from-mnt2" > "${mnt2}/f2.txt"
    run_srun --container-image="$TEST_SIF" \
        --container-mounts="${mnt1}:/mnt1,${mnt2}:/mnt2" \
        sh -c 'cat /mnt1/f1.txt && cat /mnt2/f2.txt'
    [[ "$output" =~ "file-from-mnt1" ]]
    [[ "$output" =~ "file-from-mnt2" ]]
    rm -rf "$mnt1" "$mnt2"
}
