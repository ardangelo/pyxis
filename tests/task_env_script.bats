#!/usr/bin/env bats
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

load common

TASK_ENV_SCRIPT=/etc/pyxis/task-env.sh
TASK_ENV_TARGET=/etc/pyxis/task-env-target.sh
APPTAINER_ARGS=/etc/pyxis/apptainer-args.sh

setup() {
    case "$PYXIS_BACKEND" in
        apptainer)
            ensure_test_sif
            sudo cp "$APPTAINER_ARGS" "${APPTAINER_ARGS}.task-env.bak"
            local args_script
            args_script=$(mktemp)
            cat > "$args_script" <<'SCRIPT'
#!/bin/bash
echo '--bind=/etc/pyxis:/etc/pyxis'
SCRIPT
            sudo install -o root -g root -m 755 "$args_script" "$APPTAINER_ARGS"
            rm -f "$args_script"
            ;;
        podman)
            ensure_test_podman_image
            ;;
    esac

    sudo rm -f "$TASK_ENV_SCRIPT" "$TASK_ENV_TARGET"
}

teardown() {
    if [ -f "${APPTAINER_ARGS}.task-env.bak" ]; then
        sudo mv "${APPTAINER_ARGS}.task-env.bak" "$APPTAINER_ARGS"
    fi
    sudo rm -f "$TASK_ENV_SCRIPT" "$TASK_ENV_TARGET"
}

_image() {
    case "$PYXIS_BACKEND" in
        apptainer) echo "$TEST_SIF" ;;
        podman)    echo "$TEST_DOCKER_IMAGE" ;;
    esac
}

_install_task_env_script() {
    local source=$1
    local target=${2:-$TASK_ENV_SCRIPT}
    local mode=${3:-755}

    sudo install -o root -g root -m "$mode" "$source" "$target"
    rm -f "$source"
}


@test "task env script: exports value and Slurm IDs" {
    local script
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/sh
echo "TASK_ENV_VALUE=applied"
echo "TASK_ENV_LOCALID=${SLURM_LOCALID}"
echo "TASK_ENV_PROCID=${SLURM_PROCID}"
SCRIPT
    _install_task_env_script "$script"

    run_srun --ntasks=2 --container-image=$(_image) sh -c \
        '[ "$TASK_ENV_VALUE" = applied ] && [ "$TASK_ENV_LOCALID" = "$SLURM_LOCALID" ] && [ "$TASK_ENV_PROCID" = "$SLURM_PROCID" ]'
}

@test "task env script: missing script is nonfatal" {

    run_srun --container-image=$(_image) echo missing-script-nonfatal
    [[ "$output" == *"missing-script-nonfatal"* ]]
}

@test "task env script: nonzero script is nonfatal" {
    local script
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/sh
echo 'TASK_ENV_PARTIAL=must-not-leak'
exit 1
SCRIPT
    _install_task_env_script "$script"

    run_srun --container-image=$(_image) sh -c '[ -z "${TASK_ENV_PARTIAL+x}" ]'
}

@test "task env script: symlink is rejected" {
    local script
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/sh
echo 'TASK_ENV_SYMLINK=must-not-leak'
SCRIPT
    _install_task_env_script "$script" "$TASK_ENV_TARGET"
    sudo ln -s "$TASK_ENV_TARGET" "$TASK_ENV_SCRIPT"

    run_srun --container-image=$(_image) sh -c '[ -z "${TASK_ENV_SYMLINK+x}" ]'
}

@test "task env script: group-writable script is rejected" {
    local script
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/sh
echo 'TASK_ENV_GROUP_WRITABLE=must-not-leak'
SCRIPT
    _install_task_env_script "$script" "$TASK_ENV_SCRIPT" 775

    run_srun --container-image=$(_image) sh -c '[ -z "${TASK_ENV_GROUP_WRITABLE+x}" ]'
}

@test "task env script: 4096-byte line is accepted" {
    local script prefix padding
    script=$(mktemp)
    prefix='TASK_ENV_BOUNDARY='
    padding=$((4096 - ${#prefix}))
    cat > "$script" <<SCRIPT
#!/bin/sh
printf '%s' '$prefix'
head -c $padding /dev/zero | tr '\0' x
printf '\n'
SCRIPT
    _install_task_env_script "$script"

    run_srun --container-image=$(_image) sh -c '[ -n "$TASK_ENV_BOUNDARY" ]'
}

@test "task env script: 4097-byte line rejects whole result" {
    local script prefix padding
    script=$(mktemp)
    prefix='TASK_ENV_OVERSIZED='
    padding=$((4097 - ${#prefix}))
    cat > "$script" <<SCRIPT
#!/bin/sh
echo 'TASK_ENV_PARTIAL=must-not-leak'
printf '%s' '$prefix'
head -c $padding /dev/zero | tr '\0' x
printf '\n'
SCRIPT
    _install_task_env_script "$script"

    run_srun --container-image=$(_image) sh -c '[ -z "${TASK_ENV_PARTIAL+x}" ]'
}

@test "task env script: 64 lines are accepted" {
    local script
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/sh
for i in $(seq 1 64); do
    printf 'TASK_ENV_LINE_%02d=%d\n' "$i" "$i"
done
SCRIPT
    _install_task_env_script "$script"

    run_srun --container-image=$(_image) sh -c '[ "$TASK_ENV_LINE_64" = 64 ]'
}

@test "task env script: 65th line rejects whole result" {
    local script
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/sh
for i in $(seq 1 65); do
    printf 'TASK_ENV_LINE_%02d=%d\n' "$i" "$i"
done
SCRIPT
    _install_task_env_script "$script"

    run_srun --container-image=$(_image) sh -c '[ -z "${TASK_ENV_LINE_01+x}" ]'
}
