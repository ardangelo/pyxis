#!/bin/bash
# Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
# SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: Apache-2.0
#
# Default Pyxis hardware passthrough arguments for Apptainer.
#
# Apptainer propagates the host devtmpfs at /dev into containers via
# shared mount propagation.  This mount does NOT have MNT_NODEV, so all
# host device nodes (/dev/cxi*, /dev/kfd, /dev/dri/*, /dev/xpmem) are
# accessible without any --bind flags.
#
# Using --bind for /dev/* paths is COUNTERPRODUCTIVE: it creates a new
# bind mount inside the user namespace, which the kernel stamps with
# MNT_NODEV (because it was created in a non-init user namespace).
# Device opens through an MNT_NODEV mount return EPERM unconditionally.
#
# Similarly, --rocm and --nv perform internal --bind of /dev/kfd,
# /dev/dri/*, /dev/nvidia* which shadow the working propagated devices
# with broken MNT_NODEV mounts.  They also bind host GPU libraries into
# the container, which conflicts with self-contained images (e.g. NGPE)
# that ship their own GPU stack.
#
# The Podman backend is different: it creates a minimal tmpfs /dev, so
# it still requires explicit device passthrough via podman-args.sh.
#
# Site administrators can replace this script via the backend_args_script=
# option in plugstack.conf.
#
exit 0
