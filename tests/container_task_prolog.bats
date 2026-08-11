#!/usr/bin/env bats
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

load ./common

setup_file() {
    # Pre-build/pull the test image for the active backend.
    source "${BATS_TEST_DIRNAME}/common.bash"
    _PROLOG_TEST_IMAGE=$(test_image_for_backend)
    export _PROLOG_TEST_IMAGE

    _PROLOG_FIXTURE_DIR="${BATS_FILE_TMPDIR}/fixtures"
    mkdir -p "$_PROLOG_FIXTURE_DIR"
    cp "${BATS_TEST_DIRNAME}"/fixtures/*.sh "$_PROLOG_FIXTURE_DIR/"
    chmod 755 "$_PROLOG_FIXTURE_DIR"/*.sh
    export _PROLOG_FIXTURE_DIR
}

setup() {
    # Ensure _PROLOG_TEST_IMAGE is set (fallback if setup_file export didn't propagate).
    _PROLOG_TEST_IMAGE="${_PROLOG_TEST_IMAGE:-$(test_image_for_backend)}"
}

@test "--container-task-prolog: sets environment variables" {
    run_srun --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/export-prolog.sh:/tmp/prolog.sh:ro \
        --container-task-prolog=/tmp/prolog.sh \
        /bin/sh -c 'echo $TEST_PROLOG_VAR'
    [ "${lines[-1]}" == "hello_from_prolog" ]
}

@test "--container-task-prolog: unset removes variables" {
    run_srun --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/unset-prolog.sh:/tmp/prolog.sh:ro \
        --container-task-prolog=/tmp/prolog.sh \
        /bin/sh -c 'echo HOME=${HOME:-UNSET}'
    [ "${lines[-1]}" == "HOME=UNSET" ]
}

@test "--container-task-prolog: print logs to user output" {
    run_srun --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/print-prolog.sh:/tmp/prolog.sh:ro \
        --container-task-prolog=/tmp/prolog.sh \
        /bin/true
    [[ "${output}" == *"hello from prolog"* ]]
}

@test "--container-task-prolog: runs as job user not root" {
    run_srun --container-image "${_PROLOG_TEST_IMAGE}" --no-container-remap-root \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/uid-prolog.sh:/tmp/prolog.sh:ro \
        --container-task-prolog=/tmp/prolog.sh \
        /bin/sh -c 'echo $PROLOG_UID'
    [ "${lines[-1]}" != "0" ]
    [ "${lines[-1]}" == "$(id -u)" ]
}

@test "--container-task-prolog: cannot escalate to host root" {
    run_srun --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/escalate-prolog.sh:/tmp/prolog.sh:ro \
        --container-task-prolog=/tmp/prolog.sh \
        /bin/sh -c 'echo ESCALATION=$ESCALATION READONLY_BYPASS=$READONLY_BYPASS'
    [[ "${output}" == *"ESCALATION=no"* ]]
    [[ "${output}" == *"READONLY_BYPASS=no"* ]]
}

@test "--container-task-prolog: nonexistent path fails task" {
    run_srun_unchecked --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-task-prolog=/nonexistent/prolog.sh \
        /bin/true
    [ "${status}" -ne 0 ]
}

@test "--container-task-prolog: non-zero exit fails task" {
    run_srun_unchecked --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/fail-prolog.sh:/tmp/prolog.sh:ro \
        --container-task-prolog=/tmp/prolog.sh \
        /bin/true
    [ "${status}" -ne 0 ]
}

@test "--container-task-prolog: PYXIS_CONTAINER_TASK_PROLOG env var" {
    export PYXIS_CONTAINER_TASK_PROLOG=/tmp/prolog.sh
    run_srun --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-mounts=${_PROLOG_FIXTURE_DIR}/export-prolog.sh:/tmp/prolog.sh:ro \
        /bin/sh -c 'echo $TEST_PROLOG_VAR'
    [ "${lines[-1]}" == "hello_from_prolog" ]
    unset PYXIS_CONTAINER_TASK_PROLOG
}

@test "--container-task-prolog: relative path is rejected" {
    run_srun_unchecked --container-image "${_PROLOG_TEST_IMAGE}" \
        --container-task-prolog=relative/path.sh \
        /bin/true
    [ "${status}" -ne 0 ]
}
