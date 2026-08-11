#!/bin/bash
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0
#
# Default Pyxis runtime arguments for Podman.
#
# This script is executed by the Pyxis SPANK plugin (slurmstepd context)
# before launching a Podman container. It outputs one Podman CLI argument
# per line, including required runtime mounts and detected hardware.
#
# Site administrators can edit this script or replace it entirely via
# the backend_args_script= option in plugstack.conf.
#

# Slurm runtime state, including PMIx sockets
echo "--volume=/var/spool/slurm:/var/spool/slurm"

# NVIDIA GPU
[ -e /dev/nvidia0 ] && echo "--gpus=all"

# AMD ROCm GPU
if [ -e /dev/kfd ]; then
	echo "--device=/dev/kfd"
	echo "--device=/dev/dri"
fi

# CXI (HPE Slingshot) network devices
for dev in /dev/cxi*; do
	[ -e "$dev" ] && echo "--device=$dev"
done

# XPMEM cross-process memory access
[ -e /dev/xpmem ] && echo "--device=/dev/xpmem"

exit 0
