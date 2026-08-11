#!/usr/bin/env bats
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

load ./common

setup_file() {
    ensure_test_podman_image
}

_pod_tmpdir=""

setup() {
    _pod_tmpdir=""
    container_cleanup podman-test || true
}

teardown() {
    unset XDG_RUNTIME_DIR
    [ -n "$_pod_tmpdir" ] && rm -rf "$_pod_tmpdir" || true
    container_cleanup podman-test || true
}

@test "podman: launch from docker:// URI" {
    skip_unless_backend podman
    run_srun --container-image="$TEST_DOCKER_IMAGE" cat /etc/os-release
    [[ "$output" =~ "Alpine Linux" ]]
}

@test "podman: container runs as job user (not root)" {
    skip_unless_backend podman
    expected_uid=$(id -u)
    run_srun --container-image="$TEST_DOCKER_IMAGE" id -u
    [[ "${lines[-1]}" = "$expected_uid" ]]
}

@test "podman: host PID namespace" {
    skip_unless_backend podman
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        sh -c 'ls /proc/1/status >/dev/null 2>&1 && echo "pid1_visible"'
    [[ "$output" =~ "pid1_visible" ]]
}

@test "podman: bind mounts" {
    skip_unless_backend podman
    _pod_tmpdir=$(mktemp -d)
    echo "podman-mount-test" > "${_pod_tmpdir}/testfile"
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-mounts="${_pod_tmpdir}:/mnt" cat /mnt/testfile
    [[ "$output" =~ "podman-mount-test" ]]
}

@test "podman: environment variables passthrough" {
    skip_unless_backend podman
    export PYXIS_TEST_VAR="hello_podman"
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-env=PYXIS_TEST_VAR printenv PYXIS_TEST_VAR
    [[ "${lines[-1]}" = "hello_podman" ]]
    unset PYXIS_TEST_VAR
}

@test "podman: named container" {
    skip_unless_backend podman
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-name=podman-test true
}

@test "podman: named container reuse" {
    skip_unless_backend podman
    # Second run reuses the stopped container
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-name=podman-test cat /etc/os-release
    [[ "$output" =~ "Alpine Linux" ]]
}

@test "podman: nonexistent XDG_RUNTIME_DIR falls back" {
    skip_unless_backend podman
    _pod_tmpdir=$(mktemp -d)
    export XDG_RUNTIME_DIR="${_pod_tmpdir}/missing"
    run_srun --container-image="$TEST_DOCKER_IMAGE" true
}

@test "podman: insecure XDG_RUNTIME_DIR falls back" {
    skip_unless_backend podman
    _pod_tmpdir=$(mktemp -d)
    chmod 0755 "$_pod_tmpdir"
    export XDG_RUNTIME_DIR="$_pod_tmpdir"
    run_srun --container-image="$TEST_DOCKER_IMAGE" true
}

@test "podman: secure XDG_RUNTIME_DIR accepts warning-prefixed lookup and inspect output" {
    skip_unless_backend podman
    _pod_tmpdir=$(mktemp -d)
    chmod 0700 "$_pod_tmpdir"
    export XDG_RUNTIME_DIR="$_pod_tmpdir"
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-name=podman-test true
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-name=podman-test true
}

@test "podman: container cleanup on job exit" {
    skip_unless_backend podman
    run_srun --container-image="$TEST_DOCKER_IMAGE" true
    run_srun --container-image="$TEST_DOCKER_IMAGE" true
}

@test "podman: invalid image produces clean error" {
    skip_unless_backend podman
    run_srun_unchecked --container-image="docker://invalid.example.com/nonexistent/image:fake" true
    [ "$status" -ne 0 ]
}

@test "podman: --container-workdir sets correct CWD" {
    skip_unless_backend podman
    run_srun --container-image="$TEST_DOCKER_IMAGE" \
        --container-workdir=/tmp pwd
    [[ "${lines[-1]}" = "/tmp" ]]
}

@test "podman: --container-entrypoint is rejected" {
    skip_unless_backend podman
    run_srun_unchecked --container-image="$TEST_DOCKER_IMAGE" \
        --container-entrypoint true
    [ "$status" -ne 0 ]
    [[ "$output" =~ "--container-entrypoint is not supported by the podman backend" ]]
}
