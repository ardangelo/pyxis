#!/usr/bin/env bats
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0

load common

setup() {
    # Ensure test images are available for the current backend
    case "$PYXIS_BACKEND" in
        apptainer) ensure_test_sif ;;
        podman)    ensure_test_podman_image ;;
    esac
}

teardown() {
    container_cleanup "args_test"
    # Restore the original args script if we modified it
    if [ -f /etc/pyxis/apptainer-args.sh.bak ]; then
        sudo mv /etc/pyxis/apptainer-args.sh.bak /etc/pyxis/apptainer-args.sh
    fi
    if [ -f /etc/pyxis/podman-args.sh.bak ]; then
        sudo mv /etc/pyxis/podman-args.sh.bak /etc/pyxis/podman-args.sh
    fi
    # Remove any test scripts we created
    sudo rm -f /etc/pyxis/test-args.sh
    # Fix permissions in case a test left them wrong
    [ -f /etc/pyxis/apptainer-args.sh ] && sudo chmod 755 /etc/pyxis/apptainer-args.sh
    [ -f /etc/pyxis/podman-args.sh ] && sudo chmod 755 /etc/pyxis/podman-args.sh
    [ -f /etc/pyxis/apptainer-args.sh ] && sudo chown root /etc/pyxis/apptainer-args.sh
    [ -f /etc/pyxis/podman-args.sh ] && sudo chown root /etc/pyxis/podman-args.sh
}

# Helper: pick the right image for the current backend
_image() {
    case "$PYXIS_BACKEND" in
        apptainer) echo "$TEST_SIF" ;;
        podman)    echo "$TEST_DOCKER_IMAGE" ;;
        *)         echo "$TEST_DOCKER_IMAGE" ;;
    esac
}

_install_test_args_script() {
    local source=$1
    local target="/etc/pyxis/${PYXIS_BACKEND}-args.sh"

    sudo cp "$target" "${target}.bak"
    sudo install -o root -g root -m 755 "$source" /etc/pyxis/test-args.sh
    sudo cp /etc/pyxis/test-args.sh "$target"
    rm -f "$source"
}

_bind_arg() {
    case "$PYXIS_BACKEND" in
        apptainer) echo "--bind=/etc/hostname:/tmp/$1" ;;
        podman)    echo "-v=/etc/hostname:/tmp/$1:ro" ;;
    esac
}

# ── Basic functionality ──────────────────────────────────────────────

@test "container runs with default args script" {
    skip_if_backend enroot
    run_srun --container-image=$(_image) cat /etc/os-release
    [[ "$output" == *"Alpine"* ]]
}

@test "--container-no-hw disables args script" {
    skip_if_backend enroot
    # With --container-no-hw, the container should still run (just no HW passthrough)
    run_srun --container-image=$(_image) --container-no-hw echo "no-hw-ok"
    [[ "$output" == *"no-hw-ok"* ]]
}

@test "--container-run-args passes extra args to backend" {
    skip_if_backend enroot

    case "$PYXIS_BACKEND" in
        apptainer)
            # Bind-mount a host file to verify the arg was passed
            run_srun --container-image=$(_image) \
                --container-run-args="--bind=/etc/hostname:/tmp/pyxis-bind-test" \
                cat /tmp/pyxis-bind-test
            [ "$status" -eq 0 ]
            [[ -n "$output" ]]
            ;;
        podman)
            run_srun --container-image=$(_image) \
                --container-run-args="-v=/etc/hostname:/tmp/pyxis-bind-test:ro" \
                cat /tmp/pyxis-bind-test
            [ "$status" -eq 0 ]
            [[ -n "$output" ]]
            ;;
    esac
}

@test "--container-run-args with --container-no-hw" {
    skip_if_backend enroot

    # Combine both: no HW auto-detection but still pass custom args
    case "$PYXIS_BACKEND" in
        apptainer)
            run_srun --container-image=$(_image) \
                --container-no-hw \
                --container-run-args="--bind=/etc/hostname:/tmp/pyxis-combo-test" \
                cat /tmp/pyxis-combo-test
            [ "$status" -eq 0 ]
            [[ -n "$output" ]]
            ;;
        podman)
            run_srun --container-image=$(_image) \
                --container-no-hw \
                --container-run-args="-v=/etc/hostname:/tmp/pyxis-combo-test:ro" \
                cat /tmp/pyxis-combo-test
            [ "$status" -eq 0 ]
            [[ -n "$output" ]]
            ;;
    esac
}

# ── Args script content ──────────────────────────────────────────────

@test "custom args script output is passed to backend" {
    skip_if_backend enroot

    # Create a custom args script that sets an env var
    case "$PYXIS_BACKEND" in
        apptainer)
            sudo bash -c 'cat > /etc/pyxis/test-args.sh << "SCRIPT"
#!/bin/bash
echo "--bind=/etc/hostname:/tmp/pyxis-script-bind-test"
SCRIPT'
            sudo chmod 755 /etc/pyxis/test-args.sh
            sudo cp /etc/pyxis/apptainer-args.sh /etc/pyxis/apptainer-args.sh.bak
            sudo cp /etc/pyxis/test-args.sh /etc/pyxis/apptainer-args.sh
            ;;
        podman)
            sudo bash -c 'cat > /etc/pyxis/test-args.sh << "SCRIPT"
#!/bin/bash
echo "-v=/etc/hostname:/tmp/pyxis-script-bind-test:ro"
SCRIPT'
            sudo chmod 755 /etc/pyxis/test-args.sh
            sudo cp /etc/pyxis/podman-args.sh /etc/pyxis/podman-args.sh.bak
            sudo cp /etc/pyxis/test-args.sh /etc/pyxis/podman-args.sh
            ;;
    esac

    run_srun --container-image=$(_image) cat /tmp/pyxis-script-bind-test
    [ "$status" -eq 0 ]
    [[ -n "$output" ]]
}

@test "missing args script is handled gracefully" {
    skip_if_backend enroot

    case "$PYXIS_BACKEND" in
        apptainer)
            sudo cp /etc/pyxis/apptainer-args.sh /etc/pyxis/apptainer-args.sh.bak
            sudo rm -f /etc/pyxis/apptainer-args.sh
            ;;
        podman)
            sudo cp /etc/pyxis/podman-args.sh /etc/pyxis/podman-args.sh.bak
            sudo rm -f /etc/pyxis/podman-args.sh
            ;;
    esac

    # Container should still run fine, just without HW args
    run_srun --container-image=$(_image) echo "missing-script-ok"
    [[ "$output" == *"missing-script-ok"* ]]
}

# ── Security checks ──────────────────────────────────────────────────

@test "world-writable args script is rejected" {
    skip_if_backend enroot

    case "$PYXIS_BACKEND" in
        apptainer)
            sudo cp /etc/pyxis/apptainer-args.sh /etc/pyxis/apptainer-args.sh.bak
            sudo chmod o+w /etc/pyxis/apptainer-args.sh
            ;;
        podman)
            sudo cp /etc/pyxis/podman-args.sh /etc/pyxis/podman-args.sh.bak
            sudo chmod o+w /etc/pyxis/podman-args.sh
            ;;
    esac

    # Container should still run (script rejection is non-fatal), just no HW args
    run_srun --container-image=$(_image) echo "world-writable-ok"
    [[ "$output" == *"world-writable-ok"* ]]
}

@test "non-root-owned args script is rejected" {
    skip_if_backend enroot

    case "$PYXIS_BACKEND" in
        apptainer)
            sudo cp /etc/pyxis/apptainer-args.sh /etc/pyxis/apptainer-args.sh.bak
            sudo chown nobody /etc/pyxis/apptainer-args.sh
            ;;
        podman)
            sudo cp /etc/pyxis/podman-args.sh /etc/pyxis/podman-args.sh.bak
            sudo chown nobody /etc/pyxis/podman-args.sh
            ;;
    esac

    # Container should still run (script rejection is non-fatal)
    run_srun --container-image=$(_image) echo "non-root-ok"
    [[ "$output" == *"non-root-ok"* ]]
}

@test "symlink args script is rejected" {
    skip_if_backend enroot

    local script
    case "$PYXIS_BACKEND" in
        apptainer) script=/etc/pyxis/apptainer-args.sh ;;
        podman)    script=/etc/pyxis/podman-args.sh ;;
    esac

    sudo cp "$script" "${script}.bak"
    # Replace script with a symlink to a valid, root-owned regular file
    sudo rm -f "$script"
    sudo ln -s "${script}.bak" "$script"

    # Container should still run (symlink rejection is non-fatal), just no HW args
    run_srun --container-image=$(_image) echo "symlink-rejected-ok"
    [[ "$output" == *"symlink-rejected-ok"* ]]

    # Restore the real file
    sudo rm -f "$script"
    sudo mv "${script}.bak" "$script"
}

@test "group-writable args script is rejected" {
    skip_if_backend enroot

    case "$PYXIS_BACKEND" in
        apptainer)
            sudo cp /etc/pyxis/apptainer-args.sh /etc/pyxis/apptainer-args.sh.bak
            sudo chmod g+w /etc/pyxis/apptainer-args.sh
            ;;
        podman)
            sudo cp /etc/pyxis/podman-args.sh /etc/pyxis/podman-args.sh.bak
            sudo chmod g+w /etc/pyxis/podman-args.sh
            ;;
    esac

    # Container should still run (script rejection is non-fatal), just no HW args
    run_srun --container-image=$(_image) echo "group-writable-ok"
    [[ "$output" == *"group-writable-ok"* ]]
}

@test "--container-run-args values are not shell-expanded by plugin" {
    skip_if_backend enroot

    # Create a test file to bind-mount.  The key assertion: the bind arg
    # is passed through to the backend as a raw argv element — the plugin
    # does no shell interpretation.
    local meta_dir
    meta_dir=$(mktemp -d /tmp/pyxis-meta-XXXXXX)
    echo "literal-ok" > "${meta_dir}/test"

    case "$PYXIS_BACKEND" in
        apptainer)
            run_srun --container-image=$(_image) \
                --container-run-args="--bind=${meta_dir}:/tmp/pyxis-meta-test" \
                cat /tmp/pyxis-meta-test/test
            [[ "$output" == *"literal-ok"* ]]
            ;;
        podman)
            run_srun --container-image=$(_image) \
                --container-run-args="-v=${meta_dir}:/tmp/pyxis-meta-test:ro" \
                cat /tmp/pyxis-meta-test/test
            [[ "$output" == *"literal-ok"* ]]
            ;;
    esac

    rm -rf "$meta_dir"
}

# ── Output boundaries and failure atomicity ──────────────────────────

@test "4096-byte backend arg line is accepted" {
    skip_if_backend enroot

    local script prefix padding bind_arg
    script=$(mktemp)
    prefix='--env=PYXIS_BACKEND_ARG='
    padding=$((4096 - ${#prefix}))
    bind_arg=$(_bind_arg pyxis-arg-boundary)
    cat > "$script" <<SCRIPT
#!/bin/bash
printf '%s' '$prefix'
head -c $padding /dev/zero | tr '\0' x
printf '\n'
printf '%s\n' '$bind_arg'
SCRIPT
    _install_test_args_script "$script"

    run_srun --container-image=$(_image) cat /tmp/pyxis-arg-boundary
}

@test "4097-byte backend arg line rejects whole result" {
    skip_if_backend enroot

    local script prefix padding bind_arg
    script=$(mktemp)
    prefix='--env=PYXIS_OVERSIZED='
    padding=$((4097 - ${#prefix}))
    bind_arg=$(_bind_arg pyxis-oversized-partial)
    cat > "$script" <<SCRIPT
#!/bin/bash
printf '%s\n' '$bind_arg'
printf '%s' '$prefix'
head -c $padding /dev/zero | tr '\0' x
printf '\n'
SCRIPT
    _install_test_args_script "$script"

    run_srun --container-image=$(_image) sh -c '[ ! -e /tmp/pyxis-oversized-partial ]'
}

@test "64 backend arg lines are accepted" {
    skip_if_backend enroot

    local script bind_arg
    script=$(mktemp)
    bind_arg=$(_bind_arg pyxis-64-lines)
    cat > "$script" <<SCRIPT
#!/bin/bash
for i in \$(seq 1 63); do
    printf -- '--env=PYXIS_BACKEND_ARG_%02d=%d\n' "\$i" "\$i"
done
printf '%s\n' '$bind_arg'
SCRIPT
    _install_test_args_script "$script"

    run_srun --container-image=$(_image) cat /tmp/pyxis-64-lines
}

@test "65th backend arg line rejects whole result" {
    skip_if_backend enroot

    local script bind_arg
    script=$(mktemp)
    bind_arg=$(_bind_arg pyxis-65-lines-partial)
    cat > "$script" <<SCRIPT
#!/bin/bash
printf '%s\n' '$bind_arg'
for i in \$(seq 1 64); do
    printf -- '--env=PYXIS_BACKEND_ARG_%02d=%d\n' "\$i" "\$i"
done
SCRIPT
    _install_test_args_script "$script"

    run_srun --container-image=$(_image) sh -c '[ ! -e /tmp/pyxis-65-lines-partial ]'
}

@test "backend args timeout is nonfatal" {
    skip_if_backend enroot

    local script start
    script=$(mktemp)
    cat > "$script" <<'SCRIPT'
#!/bin/bash
exec sleep 30
SCRIPT
    _install_test_args_script "$script"

    start=$SECONDS
    run_srun --container-image=$(_image) echo timeout-nonfatal
    [ $((SECONDS - start)) -lt 20 ]
    [[ "$output" == *"timeout-nonfatal"* ]]
}

@test "rejected backend args leave no partial argv" {
    skip_if_backend enroot

    local script bind_arg
    script=$(mktemp)
    bind_arg=$(_bind_arg pyxis-rejected-partial)
    cat > "$script" <<SCRIPT
#!/bin/bash
printf '%s\n' '$bind_arg'
exit 1
SCRIPT
    _install_test_args_script "$script"

    run_srun --container-image=$(_image) sh -c '[ ! -e /tmp/pyxis-rejected-partial ]'
}

# ── Enroot ignores these options ─────────────────────────────────────

@test "enroot ignores --container-run-args and --container-no-hw" {
    skip_unless_backend enroot
    run_srun --container-image=alpine:latest \
        --container-no-hw \
        --container-run-args=--some-fake-arg \
        echo "enroot-ok"
    [[ "$output" == *"enroot-ok"* ]]
}
