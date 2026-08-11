/*
 * Copyright (c) 2020-2026, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PYXIS_SLURMSTEPD_H_
#define PYXIS_SLURMSTEPD_H_

#include <linux/limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include <slurm/spank.h>

#include "common.h"
#include "config.h"

struct job_info {
	uid_t uid;
	gid_t gid;
	int ngids;
	gid_t *gids;
	bool privileged;
	uint32_t jobid;
	uint32_t stepid;
	uint32_t local_task_count;
	uint32_t total_task_count;
	char **environ;
	char cwd[PATH_MAX];
};

struct shared_memory {
	pthread_mutex_t mutex;
	atomic_uint init_tasks;
	atomic_uint started_tasks;
	atomic_uint completed_tasks;
	pid_t pid;
	pid_t ns_pid;
};

/* Dispatcher entry points */
int pyxis_slurmstepd_init(spank_t sp, int ac, char **av);

int pyxis_slurmstepd_post_opt(spank_t sp, int ac, char **av);

int pyxis_slurmstepd_exit(spank_t sp, int ac, char **av);

/* Shared utility functions used by all backends */
int job_get_info(spank_t sp, struct job_info *job);

int slurm_clear_env(void);

int job_get_env(spank_t sp, struct job_info *job);

int read_proc_environ(pid_t pid, char **result, size_t *size);

struct shared_memory *shm_init(void);

int shm_destroy(struct shared_memory *shm);

int spank_copy_env(spank_t sp, const char *from, const char *to, int overwrite);

bool pytorch_setup_needed(spank_t sp);

int pytorch_setup(spank_t sp);

int spank_ensure_path_has_bin(spank_t sp);

int run_task_env_script(spank_t sp, const char *script_path);

int container_run_task_prolog(spank_t sp, const char *script_path);

int run_backend_args_script(const char *script_path, char ***out_args, size_t *out_len);

const char *default_backend_args_script(enum pyxis_backend backend);
#endif /* PYXIS_SLURMSTEPD_H_ */
