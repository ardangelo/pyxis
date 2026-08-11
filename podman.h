/*
 * Copyright (c) 2024, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 *
 * Podman execution layer for Pyxis.
 */

#ifndef PODMAN_H
#define PODMAN_H

#include <stdbool.h>
#include <stdio.h>
#include <unistd.h>

pid_t podman_exec(uid_t uid, gid_t gid, int ngids, const gid_t *gids,
		  int log_fd, int (*callback)(void), char *const argv[]);

int podman_exec_wait(uid_t uid, gid_t gid, int ngids, const gid_t *gids,
		     int log_fd, int (*callback)(void), char *const argv[]);

FILE *podman_exec_output(uid_t uid, gid_t gid, int ngids, const gid_t *gids,
			 int (*callback)(void), char *const argv[]);

void podman_print_log(int log_fd, bool error);

#endif /* PODMAN_H */
