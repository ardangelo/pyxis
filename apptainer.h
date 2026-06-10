/*
 * Copyright (c) 2020, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 *
 * Apptainer execution layer for Pyxis.
 */

#ifndef APPTAINER_H_
#define APPTAINER_H_

#include <sys/types.h>
#include <stdbool.h>
#include <stdio.h>

typedef int (*child_cb)(void);

pid_t apptainer_exec(uid_t uid, gid_t gid, int log_fd,
		     child_cb callback, char *const argv[]);

int apptainer_exec_wait(uid_t uid, gid_t gid, int log_fd,
			child_cb callback, char *const argv[]);

FILE *apptainer_exec_output(uid_t uid, gid_t gid,
			    child_cb callback, char *const argv[]);

void apptainer_print_log(int log_fd, bool error);

#define APPTAINER_INSTANCE_NAME_MAX 256
#define APPTAINER_INSTANCE_LIST_MAX (256 * 1024)

struct apptainer_instance {
	char name[APPTAINER_INSTANCE_NAME_MAX];
	pid_t pid;
};

/*
 * Parse Apptainer instance list JSON from the given FILE*.
 * Forks a child process that drops privileges to uid/gid before parsing,
 * isolating the plugin from untrusted output.
 *
 * Returns 0 on success with *out pointing to a malloc'd array of instances
 * and *count set to the number of entries. Caller must free(*out).
 * Returns -1 on error.
 */
int apptainer_parse_instances(FILE *fp, uid_t uid, gid_t gid,
			      struct apptainer_instance **out, int *count);

#endif /* APPTAINER_H_ */
