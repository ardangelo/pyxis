/*
 * Copyright (c) 2020-2025, NVIDIA CORPORATION. All rights reserved.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>

#include <slurm/spank.h>

#include "config.h"

int parse_bool(const char *s)
{
	if (strcmp(s, "1") == 0 || strcmp(s, "true") == 0 || strcmp(s, "yes") == 0 || strcmp(s, "y") == 0)
		return (true);

	if (strcmp(s, "0") == 0 || strcmp(s, "false") == 0 || strcmp(s, "no") == 0 || strcmp(s, "n") == 0)
		return (false);

	return (-1);
}

int pyxis_config_parse(struct plugin_config *config, int ac, char **av)
{
	int ret;
	const char *optarg;

	memset(config, 0, sizeof(*config));

	/*
	 * Since Slurm might not be configured to integrate with PAM and
	 * logind, we can't assume /run/user/<uid> will be present.
	 * Instead, we default to using a new directory under an existing tmpfs: /run/pyxis.
	 */
	strcpy(config->runtime_path, "/run/pyxis");
	config->execute_entrypoint = false;
	config->container_scope = SCOPE_GLOBAL;
	config->sbatch_support = true;
	config->use_enroot_load = false;
	config->importer_path[0] = '\0';
	config->task_env_script[0] = '\0';
	config->use_squashfuse = false;
	config->backend = BACKEND_ENROOT;
	config->backend_args_script[0] = '\0';

	for (int i = 0; i < ac; ++i) {
		if (strncmp("runtime_path=", av[i], 13) == 0) {
			optarg = av[i] + 13;
			ret = snprintf(config->runtime_path, sizeof(config->runtime_path), "%s", optarg);
			if (ret < 0 || ret >= sizeof(config->runtime_path)) {
				slurm_error("pyxis: runtime_path: path too long: %s", optarg);
				return (-1);
			}
		} else if (strncmp("execute_entrypoint=", av[i], 19) == 0) {
			optarg = av[i] + 19;
			ret = parse_bool(optarg);
			if (ret < 0) {
				slurm_error("pyxis: execute_entrypoint: invalid value: %s", optarg);
				return (-1);
			}
			config->execute_entrypoint = ret;
		} else if (strncmp("container_scope=", av[i], 16) == 0) {
			optarg = av[i] + 16;
			if (strcmp(optarg, "job") == 0)
				config->container_scope = SCOPE_JOB;
			else if (strcmp(optarg, "global") == 0)
				config->container_scope = SCOPE_GLOBAL;
			else {
				slurm_error("pyxis: container_scope: invalid value: %s", optarg);
				return (-1);
			}
		} else if (strncmp("sbatch_support=", av[i], 15) == 0) {
			optarg = av[i] + 15;
			ret = parse_bool(optarg);
			if (ret < 0) {
				slurm_error("pyxis: sbatch_support: invalid value: %s", optarg);
				return (-1);
			}
			config->sbatch_support = ret;
		} else if (strncmp("use_enroot_load=", av[i], 16) == 0) {
			optarg = av[i] + 16;
			ret = parse_bool(optarg);
			if (ret < 0) {
				slurm_error("pyxis: use_enroot_load: invalid value: %s", optarg);
				return (-1);
			}
			config->use_enroot_load = ret;
		} else if (strncmp("importer=", av[i], 9) == 0) {
			optarg = av[i] + 9;
			ret = snprintf(config->importer_path, sizeof(config->importer_path), "%s", optarg);
			if (ret < 0 || ret >= sizeof(config->importer_path)) {
				slurm_error("pyxis: importer: path too long: %s", optarg);
				return (-1);
			}
		} else if (strncmp("use_squashfuse=", av[i], 15) == 0) {
			optarg = av[i] + 15;
			ret = parse_bool(optarg);
			if (ret < 0) {
				slurm_error("pyxis: use_squashfuse: invalid value: %s", optarg);
				return (-1);
			}
			config->use_squashfuse = ret;
		} else if (strncmp("backend=", av[i], 8) == 0) {
			optarg = av[i] + 8;
			if (strcmp(optarg, "enroot") == 0)
				config->backend = BACKEND_ENROOT;
			else if (strcmp(optarg, "apptainer") == 0)
				config->backend = BACKEND_APPTAINER;
			else if (strcmp(optarg, "podman") == 0)
				config->backend = BACKEND_PODMAN;
			else {
				slurm_error("pyxis: backend: invalid value: %s (expected enroot, apptainer, or podman)", optarg);
				return (-1);
			}
		} else if (strncmp("backend_args_script=", av[i], 20) == 0) {
			optarg = av[i] + 20;
			ret = snprintf(config->backend_args_script, sizeof(config->backend_args_script), "%s", optarg);
			if (ret < 0 || (size_t)ret >= sizeof(config->backend_args_script)) {
				slurm_error("pyxis: backend_args_script: path too long: %s", optarg);
				return (-1);
			}
		} else if (strncmp("task_env_script=", av[i], 16) == 0) {
			optarg = av[i] + 16;
			ret = snprintf(config->task_env_script, sizeof(config->task_env_script), "%s", optarg);
			if (ret < 0 || (size_t)ret >= sizeof(config->task_env_script)) {
				slurm_error("pyxis: task_env_script: path too long: %s", optarg);
				return (-1);
			}
		} else {
			slurm_error("pyxis: unknown configuration option: %s", av[i]);
			return (-1);
		}
	}

	return (0);
}
