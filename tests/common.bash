#!/bin/bash
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

function log() {
    echo "${@}" >&2
}

function logf() {
    printf "${@}\n" >&2
}

# Detect active backend from plugin config
if [ -z "${PYXIS_BACKEND:-}" ]; then
    detected_backend=$(grep -h -oP 'backend=\K\w+' /usr/local/share/pyxis/pyxis.conf /etc/slurm/plugstack.conf /etc/slurm/plugstack.conf.d/*.conf 2>/dev/null | head -n 1)
    PYXIS_BACKEND=${detected_backend:-enroot}
fi
export PYXIS_BACKEND

function skip_if_backend() {
    if [ "$PYXIS_BACKEND" = "$1" ]; then
        skip "not supported on $1 backend"
    fi
}

function skip_unless_backend() {
    if [ "$PYXIS_BACKEND" != "$1" ]; then
        skip "requires $1 backend"
    fi
}

function run_enroot() {
    log "+ srun -N1 --oversubscribe enroot $@"
    run srun -N1 --oversubscribe enroot "$@"

    log "${output}"

    echo "+ exit status: ${status}"
    [ "${status}" -eq 0 ]
}

function run_srun_unchecked() {
    log "+ srun -N1 --oversubscribe --nodelist=$(hostname -s) $@"
    run srun -N1 --oversubscribe --nodelist=$(hostname -s) "$@"

    log "${output}"

    echo "+ exit status: ${status}"
}

function run_srun() {
    run_srun_unchecked "$@"
    [ "${status}" -eq 0 ]
}

function run_sbatch_unchecked() {
    log "+ sbatch --wait $@"

    slurm_log=$(mktemp)
    run sbatch --wait -o "${slurm_log}" "$@"

    log "${output}"
    logf "+ job log (${slurm_log}):\n$(cat ${slurm_log})"
    rm -f "${slurm_log}"

    echo "+ exit status: ${status}"
}

function run_sbatch() {
    run_sbatch_unchecked "$@"
    [ "${status}" -eq 0 ]
}

function enroot_cleanup() {
    for name in "$@"; do
	{ srun enroot remove -f pyxis_${name} || srun enroot remove -f pyxis_${SLURM_JOB_ID}_${name}; } >/dev/null 2>&1
    done
}

function apptainer_cleanup() {
    for name in "$@"; do
        { srun apptainer instance stop "pyxis_${name}" || srun apptainer instance stop "pyxis_${SLURM_JOB_ID}_${name}"; } >/dev/null 2>&1
    done
}

function podman_cleanup() {
    for name in "$@"; do
        { srun podman stop -t 0 "pyxis_${name}" && srun podman rm -f "pyxis_${name}"; } >/dev/null 2>&1
        { srun podman stop -t 0 "pyxis_${SLURM_JOB_ID}_${name}" && srun podman rm -f "pyxis_${SLURM_JOB_ID}_${name}"; } >/dev/null 2>&1
    done
}

function container_cleanup() {
    case "$PYXIS_BACKEND" in
        enroot)    enroot_cleanup "$@" ;;
        apptainer) apptainer_cleanup "$@" ;;
        podman)    podman_cleanup "$@" ;;
    esac
}

# Small test image shared across all test files
TEST_DOCKER_IMAGE="docker://alpine:latest"
TEST_SIF="/tmp/pyxis-test-alpine.sif"

function ensure_test_sif() {
    if [ ! -f "$TEST_SIF" ]; then
        apptainer build "$TEST_SIF" "$TEST_DOCKER_IMAGE"
    fi
}

function ensure_test_podman_image() {
    podman image exists docker.io/library/alpine:latest 2>/dev/null || \
        podman pull docker.io/library/alpine:latest
}

# Return the test container image appropriate for the active backend.
function test_image_for_backend() {
    case "$PYXIS_BACKEND" in
        apptainer)
            ensure_test_sif >/dev/null 2>&1
            echo "$TEST_SIF"
            ;;
        podman)
            ensure_test_podman_image >/dev/null
            echo "docker.io/library/alpine:latest"
            ;;
        enroot|*)
            echo "$TEST_DOCKER_IMAGE"
            ;;
    esac
}
