/*
 * Copyright (c) 2020-2022, NVIDIA CORPORATION. All rights reserved.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ARGS_H_
#define ARGS_H_

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#include <slurm/spank.h>

#define SPANK_PYXIS_MOUNTS_MAX (PATH_MAX * 8)

struct mount_entry {
	char *source;
	char *target;
	char *flags;
};

struct plugin_args {
	char *image;
	struct mount_entry *mounts;
	size_t mounts_len;
	char *workdir;
	char *container_name;
	char *container_name_flags;
	char *container_save;
	int mount_home;
	int remap_root;
	int entrypoint;
	int entrypoint_log;
	int writable;
	int unshare_net;
	int unshare_ipc;
	int unshare_uts;
	char **env_vars;
	size_t env_vars_len;
	char **run_args;
	size_t run_args_len;
	int no_hw;
	char *container_task_prolog;
};

struct plugin_args *pyxis_args_register(spank_t sp);

bool pyxis_args_enabled(void);

int add_mount(const char *source, const char *target, const char *flags);

void remove_all_mounts(void);

void pyxis_args_free(void);

void pyxis_args_check_environment_variables(spank_t sp);

#endif /* ARGS_H_ */
