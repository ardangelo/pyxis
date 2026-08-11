/*
 * Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/limits.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <paths.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <slurm/spank.h>

#include "pyxis_slurmstepd.h"
#include "backend.h"
#include "common.h"
#include "config.h"
#include "args.h"
#include "seccomp_filter.h"
#include "enroot.h"
#include "importer.h"

struct container {
	char *name;
	char *squashfs_path;
	char *save_path;
	char *cwd_path;
	bool reuse_rootfs;
	bool reuse_ns;
	bool temporary_rootfs;
	bool use_enroot_import;
	bool use_enroot_load;
	bool use_importer;
	bool use_squashfuse;
	int userns_fd;
	int mntns_fd;
	int cgroupns_fd;
	int netns_fd;
	int ipcns_fd;
	int utsns_fd;
};


struct plugin_context {
	bool enabled;
	int log_fd;
	struct plugin_config config;
	struct plugin_args *args;
	struct job_info job;
	struct container container;
	int user_init_rv;
	struct shared_memory *shm;
};

static double timespec_diff_ms(const struct timespec *start, const struct timespec *end)
{
	return (end->tv_sec - start->tv_sec) * 1000.0 + (end->tv_nsec - start->tv_nsec) / 1000000.0;
}

static struct plugin_context context = {
	.enabled = false,
	.log_fd = -1,
	.config = { .runtime_path = { 0 } },
	.args = NULL,
	.job = {
		.uid = -1, .gid = -1, .ngids = 0, .gids = NULL, .privileged = false,
		.jobid = 0, .stepid = 0,
		.local_task_count = 0, .total_task_count = 0,
		.environ = NULL, .cwd = { 0 }
	},
	.container = {
		.name = NULL, .squashfs_path = NULL, .save_path = NULL, .cwd_path = NULL,
		.reuse_rootfs = false, .reuse_ns = false, .temporary_rootfs = false,
		.use_enroot_import = false, .use_enroot_load = false,
		.use_importer = false, .use_squashfuse = false,
		.userns_fd = -1, .mntns_fd = -1, .cgroupns_fd = -1, .netns_fd = -1, .ipcns_fd = -1, .utsns_fd = -1,
	},
	.user_init_rv = 0,
};

static bool pyxis_execute_entrypoint(void)
{
	return context.args->entrypoint == 1 || (context.args->entrypoint == -1 && context.config.execute_entrypoint == true);
}

static bool pyxis_can_direct_start_squashfs(void)
{
	return context.config.use_squashfuse &&
	       context.container.temporary_rootfs &&
	       context.args->container_save == NULL;
}

int pyxis_slurmstepd_enroot_init(spank_t sp, int ac, char **av)
{
	int ret;

	ret = pyxis_config_parse(&context.config, ac, av);
	if (ret < 0) {
		slurm_error("pyxis: failed to parse configuration");
		return (-1);
	}

	context.args = pyxis_args_register(sp);
	if (context.args == NULL) {
		slurm_error("pyxis: failed to register arguments");
		return (-1);
	}

	return (0);
}

static int enroot_job_get_info(spank_t sp, struct job_info *job)
{
	spank_err_t rc;
	char allow_superuser[] = "false";
	int ret;

	ret = job_get_info(sp, job);
	if (ret < 0)
		return (-1);

	rc = spank_getenv(sp, "ENROOT_ALLOW_SUPERUSER", allow_superuser, sizeof(allow_superuser));
	if (rc == ESPANK_SUCCESS) {
		if (job->uid == 0 && strcasecmp(allow_superuser, "no") != 0 && strcasecmp(allow_superuser, "false") != 0 &&
		    strcasecmp(allow_superuser, "n") != 0 && strcasecmp(allow_superuser, "f") != 0) {
			job->privileged = true;
		}
	}

	return (0);
}


/* As root, create the per-user runtime directory where temporary squashfs files are stored. */
static int enroot_create_user_runtime_dir(void)
{
	int ret;
	char path[PATH_MAX];

	ret = snprintf(path, sizeof(path), "%s/%u", context.config.runtime_path, context.job.uid);
	if (ret < 0 || ret >= sizeof(path))
		return (-1);

	ret = mkdir(path, 0700);
	if (ret < 0 && errno != EEXIST) {
		slurm_error("pyxis: couldn't mkdir %s: %s", path, strerror(errno));
		return (-1);
	}
	if (ret < 0 && errno == EEXIST)
		return (0);

	ret = chown(path, context.job.uid, context.job.gid);
	if (ret < 0) {
		slurm_error("pyxis: couldn't chown %s: %s", path, strerror(errno));
		rmdir(path);
		return (-1);
	}

	return (0);
}

int pyxis_slurmstepd_enroot_post_opt(spank_t sp, int ac, char **av)
{
	int ret;

	/* Check environment variables for default values after command-line processing */
	pyxis_args_check_environment_variables(sp);

	if (!pyxis_args_enabled())
		return (0);

	context.enabled = true;

	ret = enroot_job_get_info(sp, &context.job);
	if (ret < 0)
		return (-1);

	ret = enroot_create_user_runtime_dir();
	if (ret < 0)
		return (-1);

	return (0);
}

static int enroot_new_log(void)
{
	xclose(context.log_fd);

	/* We can use CLOEXEC here since we dup2(2) this file descriptor when needed. */
	context.log_fd = pyxis_memfd_create("enroot-log", MFD_CLOEXEC);
	if (context.log_fd < 0)
		slurm_info("pyxis: couldn't create in-memory log file: %s", strerror(errno));

	return (context.log_fd);
}

/*
 * List of environment variables that should not be passed from the Slurm job to enroot.
 */

#define PYXIS_ENV_ENTRY(s) { s, sizeof(s) - 1 }
static const struct {
	const char *name;
	size_t len;
} enroot_deny_env[] = {
	PYXIS_ENV_ENTRY("PATH="),
	PYXIS_ENV_ENTRY("LD_LIBRARY_PATH="),
	PYXIS_ENV_ENTRY("LD_PRELOAD="),
	PYXIS_ENV_ENTRY("SLURM_PROCID="),
	PYXIS_ENV_ENTRY("SLURM_LOCALID="),
	PYXIS_ENV_ENTRY("SLURM_TASK_PID="),
	PYXIS_ENV_ENTRY("PMIX_RANK="),
	PYXIS_ENV_ENTRY("PMI_FD="),
	PYXIS_ENV_ENTRY("ENROOT_LIBRARY_PATH="),
	PYXIS_ENV_ENTRY("ENROOT_SYSCONF_PATH="),
	PYXIS_ENV_ENTRY("ENROOT_RUNTIME_PATH="),
	PYXIS_ENV_ENTRY("ENROOT_CACHE_PATH="),
	PYXIS_ENV_ENTRY("ENROOT_DATA_PATH="),
	PYXIS_ENV_ENTRY("ENROOT_TEMP_PATH="),
	PYXIS_ENV_ENTRY("ENROOT_ZSTD_OPTIONS="),
	PYXIS_ENV_ENTRY("ENROOT_TRANSFER_RETRIES="),
	PYXIS_ENV_ENTRY("ENROOT_CONNECT_TIMEOUT="),
	PYXIS_ENV_ENTRY("ENROOT_MAX_CONNECTIONS="),
	PYXIS_ENV_ENTRY("ENROOT_ALLOW_HTTP="),
	{ NULL, 0 }
};
#undef PYXIS_ENV_ENTRY

static int try_import_env(char *string)
{
	for (int i = 0; enroot_deny_env[i].name != NULL; ++i) {
		if (strncmp(string, enroot_deny_env[i].name, enroot_deny_env[i].len) == 0)
			return (0);
	}

	if (putenv(string) < 0)
		return (-1);

	return (0);
}

static int enroot_import_job_env(char **env)
{
	if (env == NULL)
		return (-1);

	/* Import all allowed environment variables from the job */
	for (int i = 0; env[i]; ++i) {
		if (try_import_env(env[i]) < 0)
			return (-1);
	}

	return (0);
}

static int setenv_unsigned(const char *name, unsigned int value)
{
	int ret;
	char buf[11];

	ret = snprintf(buf, sizeof(buf), "%u", value);
	if (ret < 0 || ret >= sizeof(buf))
		return (-1);

	return setenv(name, buf, 1);
}

static int enroot_set_env(void)
{
	if (slurm_clear_env() < 0)
		return (-1);

	if (enroot_import_job_env(context.job.environ) < 0)
		return (-1);

	/* Use SPANK job credentials instead of task cleanup environment values. */
	if (setenv_unsigned("SLURM_JOB_UID", context.job.uid) < 0)
		return (-1);

	if (setenv_unsigned("SLURM_JOB_GID", context.job.gid) < 0)
		return (-1);

	if (context.args->mount_home == 0) {
		if (setenv("ENROOT_MOUNT_HOME", "n", 1) < 0)
			return (-1);
	} else if (context.args->mount_home == 1) {
		if (setenv("ENROOT_MOUNT_HOME", "y", 1) < 0)
			return (-1);
	} else {
		/* If mount_home was not set by the user, we rely on the setting specified in the enroot config. */
	}

	if (context.args->remap_root == 0) {
		if (setenv("ENROOT_REMAP_ROOT", "n", 1) < 0)
			return (-1);
	} else if (context.args->remap_root == 1) {
		if (setenv("ENROOT_REMAP_ROOT", "y", 1) < 0)
			return (-1);
	} else {
		/* If remap_root was not set by the user, we rely on the setting specified in the enroot config. */
	}

	if (context.args->writable == 0) {
		if (setenv("ENROOT_ROOTFS_WRITABLE", "n", 1) < 0)
			return (-1);
	} else if (context.args->writable == 1) {
		if (setenv("ENROOT_ROOTFS_WRITABLE", "y", 1) < 0)
			return (-1);
	} else {
		/* If writable/readonly was not set by the user, we rely on the setting specified in the enroot config. */
	}

	if (context.args->unshare_net == 1) {
		if (setenv("ENROOT_UNSHARE_NET", "y", 1) < 0)
			return (-1);
	}

	if (context.args->unshare_ipc == 1) {
		if (setenv("ENROOT_UNSHARE_IPC", "y", 1) < 0)
			return (-1);
	}

	if (context.args->unshare_uts == 1) {
		if (setenv("ENROOT_UNSHARE_UTS", "y", 1) < 0)
			return (-1);
	}

	if (setenv("PYXIS_RUNTIME_PATH", context.config.runtime_path, 1) < 0)
		return (-1);

	if (setenv("PYXIS_VERSION", PYXIS_VERSION, 1) < 0)
		return (-1);

	return (0);
}

static pid_t enroot_exec_ctx(char *const argv[])
{
	return enroot_exec(context.job.uid, context.job.gid, context.job.ngids, context.job.gids,
			   enroot_new_log(), enroot_set_env, argv);
}

static int enroot_exec_wait_ctx(char *const argv[])
{
	return enroot_exec_wait(context.job.uid, context.job.gid, context.job.ngids, context.job.gids,
				enroot_new_log(), enroot_set_env, argv);
}

static FILE *enroot_exec_output_ctx(char *const argv[])
{
	return enroot_exec_output(context.job.uid, context.job.gid, context.job.ngids, context.job.gids,
				  enroot_set_env, argv);
}

static void enroot_print_log_ctx(bool error)
{
	if (context.log_fd >= 0)
		memfd_print_log(&context.log_fd, error, "enroot");
}

/*
 * Returns -1 if an error occurs.
 * Returns 0 and set *pid==-1 if container doesn't exist.
 * Returns 0 and set *pid==0 if container exists but is not running.
 * Returns 0 and set *pid>0 (the container PID) if the container exists and is running.
 */
static int enroot_container_get(const char *name, pid_t *pid)
{
	FILE *fp;
	char *line;
	char *ctr_name, *ctr_pid, *saveptr;
	unsigned long n;
	int rv = -1;

	if (name == NULL || strlen(name) == 0 || pid == NULL)
		return (-1);

	*pid = -1;

	fp = enroot_exec_output_ctx((char *const[]){ "enroot", "list", "-f", NULL });
	if (fp == NULL) {
		slurm_error("pyxis: couldn't get list of existing container filesystems");
		return (-1);
	}

	/* Skip headers line */
	line = get_line_from_file(fp);
	if (line == NULL) {
		slurm_error("pyxis: \"enroot list -f\" did not produce any usable output");
		goto fail;
	}
	free(line);
	line = NULL;

	while ((line = get_line_from_file(fp)) != NULL) {
		ctr_name = strtok_r(line, " ", &saveptr);
		if (ctr_name == NULL || *ctr_name == '\0')
			goto fail;

		if (strcmp(name, ctr_name) == 0) {
			ctr_pid = strtok_r(NULL, " ", &saveptr);
			if (ctr_pid == NULL || *ctr_pid == '\0') {
				*pid = 0;
			} else {
				errno = 0;
				n = strtoul(ctr_pid, NULL, 10);
				if (errno != 0 || n != (pid_t)n)
					goto fail;

				*pid = (pid_t)n;
			}

			break;
		}

		free(line);
		line = NULL;
	}

	rv = 0;

fail:
	free(line);
	if (fp) fclose(fp);
	return (rv);
}


static const char *container_deny_env[] = {
	"LANG",
	"LANGUAGE",
	"LC_ALL",
	NULL
};

static int spank_import_container_env(spank_t sp, pid_t pid)
{
	int ret;
	char *proc_environ = NULL;
	size_t size;
	spank_err_t rc;
	int overwrite;
	int rv = -1;

	/* First, remove unwanted locale environment variables from the job */
	for (int i = 0; container_deny_env[i] != NULL; ++i) {
		/* Check if the user explicitly requested this environment variable to be preserved */
		if (array_contains(context.args->env_vars, context.args->env_vars_len, container_deny_env[i]))
			continue;

		rc = spank_unsetenv(sp, container_deny_env[i]);
		if (rc != ESPANK_SUCCESS) {
			slurm_error("pyxis: failed to unset %s: %s", container_deny_env[i], spank_strerror(rc));
			goto fail;
		}
	}

	ret = read_proc_environ(pid, &proc_environ, &size);
	if (ret < 0) {
		slurm_error("pyxis: couldn't read /proc/%d/environ", pid);
		goto fail;
	}

	for (size_t i = 0; i < size;) {
		char *key, *value;

		value = proc_environ + i;
		key = strsep(&value, "=");

		if (value == NULL) {
			i += strlen(key) + 1;
			continue;
		}

		overwrite = 1;
		if (array_contains(context.args->env_vars, context.args->env_vars_len, key))
			overwrite = 0;

		rc = spank_setenv(sp, key, value, overwrite);
		if (rc != ESPANK_SUCCESS && rc != ESPANK_ENV_EXISTS) {
			slurm_error("pyxis: failed to set %s: %s", key, spank_strerror(rc));
			goto fail;
		}
		i += strlen(key) + 1 + strlen(value) + 1;
	}

	rv = 0;

fail:
	free(proc_environ);
	return (rv);
}

static int enroot_container_create(void)
{
	int ret;
	char *enroot_uri = NULL;
	struct timespec start_time, end_time;
	int rv = -1;

	if (context.container.use_squashfuse && !context.container.use_importer) {
		slurm_info("pyxis: skipping container creation (squashfuse enabled)");
		return 0;
	}

	if (context.container.use_enroot_import || context.container.use_enroot_load || context.container.use_importer) {
		if (strncmp("docker://", context.args->image, sizeof("docker://") - 1) == 0 ||
		    strncmp("dockerd://", context.args->image, sizeof("dockerd://") - 1) == 0) {
			enroot_uri = strdup(context.args->image);
			if (enroot_uri == NULL)
				goto fail;
		} else {
			/* Assume `image` is an enroot URI for a docker image. */
			ret = xasprintf(&enroot_uri, "docker://%s", context.args->image);
			if (ret < 0)
				goto fail;
		}

		/*
		 * Be more verbose if there is a single task in the job (it might be interactive),
		 * or if we are executing the batch step (S_JOB_TOTAL_TASK_COUNT=0)
		 */
		if (context.job.total_task_count == 0 || context.job.total_task_count == 1)
			slurm_spank_log("pyxis: importing docker image: %s", context.args->image);
	}

	clock_gettime(CLOCK_MONOTONIC, &start_time);

	if (context.container.use_enroot_load) {
		ret = enroot_exec_wait_ctx((char *const[]){ "enroot", "load", "--name", context.container.name, enroot_uri, NULL });
		if (ret < 0) {
			slurm_error("pyxis: failed to import docker image: %s", context.args->image);
			enroot_print_log_ctx(true);
			goto fail;
		}
		slurm_spank_log("pyxis: imported docker image: %s", context.args->image);
	} else {
		if (context.container.use_enroot_import) {
			ret = enroot_exec_wait_ctx((char *const[]){ "enroot", "import", "--output", context.container.squashfs_path, enroot_uri, NULL });
			if (ret < 0) {
				slurm_error("pyxis: failed to import docker image: %s", context.args->image);
				enroot_print_log_ctx(true);
				goto fail;
			}
			slurm_spank_log("pyxis: imported docker image: %s", context.args->image);
		} else if (context.container.use_importer) {
			/* Use external importer to get squashfs file */
			ret = importer_exec_get(context.config.importer_path, context.job.uid, context.job.gid,
						context.job.ngids, context.job.gids,
						enroot_set_env, enroot_uri, &context.container.squashfs_path);
			if (ret < 0) {
				slurm_error("pyxis: failed to import docker image: %s (importer: %s)", context.args->image, context.config.importer_path);
				goto fail;
			}
			slurm_spank_log("pyxis: imported docker image: %s", context.args->image);

			if (context.container.use_squashfuse) {
				slurm_info("pyxis: using importer squashfs directly: %s", context.container.squashfs_path);
			}
		}

		if (context.container.squashfs_path != NULL && !context.container.use_squashfuse) {
			slurm_info("pyxis: creating container filesystem: %s", context.container.name);

			ret = enroot_exec_wait_ctx((char *const[]){ "enroot", "create", "--name", context.container.name, context.container.squashfs_path, NULL });
			if (ret < 0) {
				slurm_error("pyxis: failed to create container filesystem for image: %s", context.args->image);
				enroot_print_log_ctx(true);
				goto fail;
			}
		}
	}

	clock_gettime(CLOCK_MONOTONIC, &end_time);
	slurm_info("pyxis: completed container setup in %.0f ms", timespec_diff_ms(&start_time, &end_time));

	rv = 0;

fail:
	free(enroot_uri);
	if (context.container.use_enroot_import && context.container.squashfs_path != NULL) {
		ret = unlink(context.container.squashfs_path);
		if (ret < 0)
			slurm_info("pyxis: could not remove squashfs %s: %s", context.container.squashfs_path, strerror(errno));
		free(context.container.squashfs_path);
		context.container.squashfs_path = NULL;
	}

	if (context.container.use_importer) {
		bool release_importer = false;

		/* Direct squashfuse startup needs the importer path until task cleanup. */
		if (rv < 0) {
			release_importer = true;
		} else if (!context.container.use_squashfuse) {
			release_importer = true;
		}

		if (release_importer) {
			ret = importer_exec_release(context.config.importer_path, context.job.uid, context.job.gid,
						    context.job.ngids, context.job.gids,
						    enroot_set_env);
			if (ret < 0)
				slurm_info("pyxis: could not call importer release");
			free(context.container.squashfs_path);
			context.container.squashfs_path = NULL;
		}
	}

	return (rv);
}

static int container_resolve_ns(pid_t pid, const char *name, int *fd_out)
{
	char target_path[64];
	char self_path[64];
	struct stat self_stat, target_stat;
	int target_fd;
	int ret;

	*fd_out = -1;

	ret = snprintf(target_path, sizeof(target_path), "/proc/%d/ns/%s", pid, name);
	if (ret < 0 || (size_t)ret >= sizeof(target_path))
		return (-1);

	target_fd = open(target_path, O_RDONLY | O_CLOEXEC);
	if (target_fd < 0) {
		slurm_error("pyxis: unable to open %s namespace file: %s", name, strerror(errno));
		return (-1);
	}

	ret = snprintf(self_path, sizeof(self_path), "/proc/self/ns/%s", name);
	if (ret < 0 || (size_t)ret >= sizeof(self_path))
		goto fail;

	if (stat(self_path, &self_stat) < 0) {
		slurm_error("pyxis: unable to stat self %s namespace: %s", name, strerror(errno));
		goto fail;
	}
	if (fstat(target_fd, &target_stat) < 0) {
		slurm_error("pyxis: unable to fstat container %s namespace: %s", name, strerror(errno));
		goto fail;
	}

	if (self_stat.st_dev == target_stat.st_dev && self_stat.st_ino == target_stat.st_ino) {
		/* Same namespace */
		xclose(target_fd);
		return (0);
	}

	*fd_out = target_fd;
	return (0);

fail:
	xclose(target_fd);
	return (-1);
}

static int container_get_namespaces(pid_t pid, struct container *container)
{
	int ret;
	char path[PATH_MAX];
	int rv = -1;

	ret = snprintf(path, sizeof(path), "/proc/%d/ns/user", pid);
	if (ret < 0 || ret >= sizeof(path))
		goto fail;

	container->userns_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (container->userns_fd < 0) {
		slurm_error("pyxis: unable to open user namespace file: %s", strerror(errno));
		goto fail;
	}

	ret = snprintf(path, sizeof(path), "/proc/%d/ns/mnt", pid);
	if (ret < 0 || ret >= sizeof(path))
		goto fail;

	container->mntns_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (container->mntns_fd < 0) {
		slurm_error("pyxis: unable to open mount namespace file: %s", strerror(errno));
		goto fail;
	}

	ret = snprintf(path, sizeof(path), "/proc/%d/ns/cgroup", pid);
	if (ret < 0 || ret >= sizeof(path))
		goto fail;

	container->cgroupns_fd = open(path, O_RDONLY | O_CLOEXEC);
	/* Skip cgroup namespace if not supported */
	if (container->cgroupns_fd < 0 && errno != ENOENT) {
		slurm_error("pyxis: unable to open cgroup namespace file: %s", strerror(errno));
		goto fail;
	}

	if (container_resolve_ns(pid, "net", &container->netns_fd) < 0)
		goto fail;
	if (context.args->unshare_net == 1 && container->netns_fd < 0) {
		slurm_error("pyxis: error: --container-unshare=net requested but the container is not in a separate network namespace");
		goto fail;
	}

	if (container_resolve_ns(pid, "ipc", &container->ipcns_fd) < 0)
		goto fail;
	if (context.args->unshare_ipc == 1 && container->ipcns_fd < 0) {
		slurm_error("pyxis: error: --container-unshare=ipc requested but the container is not in a separate IPC namespace");
		goto fail;
	}

	if (container_resolve_ns(pid, "uts", &container->utsns_fd) < 0)
		goto fail;
	if (context.args->unshare_uts == 1 && container->utsns_fd < 0) {
		slurm_error("pyxis: error: --container-unshare=uts requested but the container is not in a separate UTS namespace");
		goto fail;
	}

	rv = 0;

fail:
	return (rv);
}

static int container_get_cwd(pid_t pid, struct container *container)
{
	int ret;
	char path[PATH_MAX];
	char cwd[PATH_MAX];
	ssize_t len;

	ret = snprintf(path, sizeof(path), "/proc/%d/cwd", pid);
	if (ret < 0 || ret >= sizeof(path))
		return (-1);

	len = readlink(path, cwd, sizeof(cwd) - 1);
	if (len < 0) {
		slurm_error("pyxis: couldn't read container cwd: %s", strerror(errno));
		return (-1);
	}
	cwd[len] = '\0';

	container->cwd_path = strdup(cwd);
	if (container->cwd_path == NULL) {
		slurm_error("pyxis: couldn't allocate cwd path");
		return (-1);
	}

	return (0);
}

static int enroot_create_start_config(char (*path)[PATH_MAX])
{
	int ret;
	int fd = -1;
	FILE *f = NULL;
	char template[] = "/tmp/.enroot_config_XXXXXX";
	char *line = NULL;
	int rv = -1;

	ret = validate_mount_sources(context.args->mounts, context.args->mounts_len);
	if (ret < 0)
		goto fail;

	fd = mkstemp(template);
	if (fd < 0)
		goto fail;

	if (fchmod(fd, 0600) < 0)
		goto fail;

	f = fdopen(fd, "a+");
	if (f == NULL)
		goto fail;
	fd = -1;

	if (context.args->mounts_len > 0) {
		ret = fprintf(f, "mounts() {\n");
		if (ret < 0)
			goto fail;

		/* mount entries */
		for (int i = 0; i < context.args->mounts_len; ++i) {
			char *esc_src = fstab_escape(context.args->mounts[i].source);
			char *esc_dst = fstab_escape(context.args->mounts[i].target);
			char *esc_flags = fstab_escape(context.args->mounts[i].flags);
			if (esc_src == NULL || esc_dst == NULL || esc_flags == NULL) {
				free(esc_src);
				free(esc_dst);
				free(esc_flags);
				goto fail;
			}
			ret = fprintf(f, "\techo '%s %s %s'\n", esc_src, esc_dst, esc_flags);
			free(esc_src);
			free(esc_dst);
			free(esc_flags);
			if (ret < 0)
				goto fail;
		}

		ret = fprintf(f, "}\n");
		if (ret < 0)
			goto fail;
	}

	if (!pyxis_execute_entrypoint()) {
		ret = fprintf(f, "hooks() {\n");
		if (ret < 0)
			goto fail;

		/*
		 * /etc/rc.local will be sourced by /etc/rc.
		 * We call 'exec' from there and do not return control to /etc/rc.
		 */
		ret = fprintf(f, "\techo 'exec \"$@\"' > ${ENROOT_ROOTFS}/etc/rc.local\n");
		if (ret < 0)
			goto fail;

		ret = fprintf(f, "}\n");
		if (ret < 0)
			goto fail;
	}

	if (context.args->env_vars_len > 0) {
		ret = fprintf(f, "environ() {\n");
		if (ret < 0)
			goto fail;

		for (int i = 0; i < context.args->env_vars_len; ++i) {
			ret = fprintf(f, "\t[ -n \"${%1$s-}\" ] && echo \"%1$s=${%1$s}\" || :\n",
				      context.args->env_vars[i]);
			if (ret < 0)
				goto fail;
		}

		ret = fprintf(f, "}\n");
		if (ret < 0)
			goto fail;
	}

	/* print contents */
	if (fseek(f, 0, SEEK_SET) == 0) {
		slurm_verbose("pyxis: enroot start configuration script:");
		while ((line = get_line_from_file(f)) != NULL) {
			slurm_verbose("pyxis:     %s", line);
			free(line);
		}
	}

	ret = snprintf(*path, sizeof(*path), "%s", template);
	if (ret < 0 || ret >= sizeof(*path))
		goto fail;

	rv = 0;

fail:
	if (f != NULL)
		fclose(f);
	xclose(fd);

	return (rv);
}

static pid_t enroot_container_start(void)
{
	int ret;
	char conf_file[PATH_MAX] = { 0 };
	pid_t pid = -1;
	int status;
	pid_t rv = -1;
	char *target;

	if (context.container.use_squashfuse) {
		target = context.container.squashfs_path;
		slurm_info("pyxis: starting container from squashfs: %s", target);
	} else {
		target = context.container.name;
		slurm_info("pyxis: starting container: %s", target);
	}

	ret = enroot_create_start_config(&conf_file);
	if (ret < 0) {
		slurm_error("pyxis: couldn't create enroot start configuration script");
		goto fail;
	}

	/*
	 * The plugin starts the container as a subprocess and acquires handles on the
	 * container's namespaces. We must do this after the container runtime has called
	 * unshare(2) and pivot_root(2). To synchronize the plugin and the container, the
	 * shell inside the container sends itself SIGSTOP through the command "kill -STOP
	 * $$" and the plugin waits for the container to be stopped by calling waitpid(2)
	 * with the WUNTRACED option.
	 * This requires a shell inside the container, but we could do the same with a
	 * small static C program bind-mounted inside the container.
	*/
	pid = enroot_exec_ctx((char *const[]){ "enroot", "start", "--conf", conf_file, target, "sh", "-c",
					       "kill -STOP $$ ; exit 0", NULL });
	if (pid < 0) {
		slurm_error("pyxis: failed to start container");
		goto fail;
	}

	/* Wait for the child to terminate or stop itself (with WUNTRACED). */
	ret = waitpid(pid, &status, WUNTRACED);
	if (ret < 0) {
		slurm_error("pyxis: container start error: %s", strerror(errno));
		goto fail;
	}

	if (WIFEXITED(status) && (ret = WEXITSTATUS(status)) != 0) {
		slurm_error("pyxis: container start failed with error code: %d", ret);
		if (pyxis_execute_entrypoint())
			slurm_error("pyxis: if the image has an unusual entrypoint, try using --no-container-entrypoint");
		goto fail;
	}

	if (!WIFSTOPPED(status)) {
		slurm_error("pyxis: container exited too soon");
		if (pyxis_execute_entrypoint())
			slurm_error("pyxis: if the image has an unusual entrypoint, try using --no-container-entrypoint");
		goto fail;
	}

	rv = pid;

fail:
	if (rv == -1)
		enroot_print_log_ctx(true);
	else if (pyxis_execute_entrypoint() && context.args->entrypoint_log == 1)
		enroot_print_log_ctx(false);
	if (conf_file[0] != '\0')
		unlink(conf_file);

	return (rv);
}

static int enroot_container_stop(pid_t pid)
{
	int ret;

	if (pid <= 0)
		return (-1);

	ret = kill(pid, SIGCONT);
	if (ret < 0) {
		slurm_error("pyxis: couldn't send SIGCONT to container process: %s", strerror(errno));
		return (-1);
	}

	return (0);
}

int slurm_spank_enroot_user_init(spank_t sp, int ac, char **av)
{
	int ret;
	spank_err_t rc;
	int spank_argc = 0;
	char **spank_argv = NULL;
	char *container_name = NULL;
	pid_t pid;
	int rv = -1;

	if (!context.enabled)
		return (0);

	context.shm = shm_init();
	if (context.shm == NULL)
		goto fail;

	ret = job_get_env(sp, &context.job);
	if (ret < 0)
		goto fail;

	if (context.job.stepid == SLURM_BATCH_SCRIPT) {
		rc = spank_get_item(sp, S_JOB_ARGV, &spank_argc, &spank_argv);
		if (rc != ESPANK_SUCCESS) {
			slurm_error("pyxis: couldn't get job argv: %s", spank_strerror(rc));
			goto fail;
		}

		if (spank_argc == 0) {
			slurm_error("pyxis: couldn't get sbatch script: argc == 0");
			goto fail;
		}

		/* Mount the sbatch script (from the Slurmd spool dir) inside the container */
		ret = add_mount(spank_argv[0], spank_argv[0],
				"x-create=file,bind,ro,nosuid,nodev,private");
		if (ret < 0) {
			slurm_error("pyxis: couldn't add bind mount for sbatch script");
			goto fail;
		}
	}

	if (context.args->container_name != NULL) {
		if (context.config.container_scope == SCOPE_JOB)
			ret = xasprintf(&container_name, "pyxis_%u_%s", context.job.jobid, context.args->container_name);
		else
			ret = xasprintf(&container_name, "pyxis_%s", context.args->container_name);
		if (ret < 0)
			goto fail;

		ret = enroot_container_get(container_name, &pid);
		if (ret < 0) {
			slurm_error("pyxis: couldn't get list of containers");
			goto fail;
		}

		if (strcmp(context.args->container_name_flags, "create") == 0 && pid >= 0) {
			slurm_error("pyxis: error: \"create\" flag was passed to --container-name but the container already exists");
			goto fail;
		}
		if (strcmp(context.args->container_name_flags, "exec") == 0 && pid <= 0) {
			slurm_error("pyxis: error: \"exec\" flag was passed to --container-name but the container is not running");
			goto fail;
		}
		if (strcmp(context.args->container_name_flags, "no_exec") == 0 && pid > 0)
			pid = 0;

		if (pid > 0) {
			slurm_info("pyxis: reusing existing container namespaces");
			context.shm->ns_pid = pid;
			context.container.reuse_ns = true;
			context.container.reuse_rootfs = true;
		} else if (pid == 0) {
			slurm_info("pyxis: reusing existing container filesystem");
			context.container.reuse_rootfs = true;
		} else if (context.args->image == NULL) {
			slurm_error("pyxis: error: a container with name \"%s\" does not exist, and --container-image is not set",
				    container_name);
			goto fail;
		}
		context.container.name = container_name;
		container_name = NULL;
	} else {
		if (context.config.container_scope == SCOPE_JOB)
			ret = xasprintf(&context.container.name, "pyxis_%u_%u.%u", context.job.jobid, context.job.jobid, context.job.stepid);
		else
			ret = xasprintf(&context.container.name, "pyxis_%u.%u", context.job.jobid, context.job.stepid);
		if (ret < 0)
			goto fail;
		context.container.temporary_rootfs = true;
	}

	if (!context.container.reuse_rootfs) {
		if (strspn(context.args->image, "./") > 0) {
			/* Assume `image` is a path to a squashfs file. */
			if (strnlen(context.args->image, PATH_MAX) >= PATH_MAX)
				goto fail;

			context.container.squashfs_path = strdup(context.args->image);
			if (context.container.squashfs_path == NULL)
				goto fail;

			/* Check if we should mount the squashfs directly instead of creating a container */
			if (pyxis_can_direct_start_squashfs()) {
				context.container.use_squashfuse = true;
			}
		} else {
			/* Determine how the image is going to be loaded */
			if (context.config.importer_path[0] != '\0') {
				context.container.use_importer = true;
				/* Record direct squashfuse mode before task contexts fork. */
				if (pyxis_can_direct_start_squashfs())
					context.container.use_squashfuse = true;
			} else {
				/* No importer configured, use the builtin enroot import/load path */
				context.container.use_enroot_load = context.config.use_enroot_load &&
					strncmp("dockerd://", context.args->image, sizeof("dockerd://") - 1) != 0;
				context.container.use_enroot_import = !context.container.use_enroot_load;

				if (context.container.use_enroot_import) {
					ret = xasprintf(&context.container.squashfs_path, "%s/%u/%u.%u.squashfs",
							context.config.runtime_path, context.job.uid, context.job.jobid, context.job.stepid);
					if (ret < 0 || ret >= PATH_MAX)
						goto fail;
				}
			}
		}
	}

	if (context.container.reuse_ns && context.args->mounts_len > 0) {
		slurm_spank_log("pyxis: ignoring --container-mounts when attaching to a running container");
		remove_all_mounts();
	}

	if (context.args->container_save != NULL) {
		context.container.save_path = strdup(context.args->container_save);
		if (context.container.save_path == NULL)
			goto fail;
	}

	rv = 0;

fail:
	/*
	 * Errors from user_init() are not propagated back to srun. Rather than fail here and have srun
	 * report rc=0 (success), we return 0 here and throw the error in task_init()
	 * instead, which will properly propagate the error back to srun.
	 *
	 * See https://bugs.schedmd.com/show_bug.cgi?id=7573 for more details.
	 */
	if (rv != 0)
		slurm_debug("pyxis: user_init() failed with rc=%d; postponing error for now, will report later", rv);
	context.user_init_rv = rv;
	free(container_name);

	return (0);
}

static int enroot_start_once(struct container *container, struct shared_memory *shm)
{
	int ret;
	int rv = -1;

	ret = pthread_mutex_lock(&shm->mutex);
	if (ret == EOWNERDEAD) {
		pthread_mutex_consistent(&shm->mutex);
		slurm_error("pyxis: a previous task terminated unexpectedly during container setup");
		shm->pid = -1;
		shm->ns_pid = -1;
		goto fail;
	} else if (ret != 0) {
		slurm_error("pyxis: failed to acquire container setup lock: %s", strerror(ret));
		return (-1);
	}

	shm->init_tasks += 1;

	/* The first task will create and/or start the enroot container */
	if (shm->init_tasks == 1) {
		if (!container->reuse_rootfs) {
			ret = enroot_container_create();
			if (ret < 0)
				goto fail;
		}
		shm->pid = enroot_container_start();
		if (shm->pid < 0 && container->use_importer && container->use_squashfuse) {
			ret = importer_exec_release(context.config.importer_path, context.job.uid, context.job.gid,
						    context.job.ngids, context.job.gids,
						    enroot_set_env);
			if (ret < 0)
				slurm_info("pyxis: could not call importer release");
			free(container->squashfs_path);
			container->squashfs_path = NULL;
		}

		if (!container->reuse_ns)
			shm->ns_pid = shm->pid;
	}

	if (shm->pid < 0 || shm->ns_pid < 0) {
		slurm_error("pyxis: container was not started successfully by another task");
		goto fail;
	}

	rv = 0;

fail:
	pthread_mutex_unlock(&shm->mutex);

	return (rv);
}

static int enroot_stop_once(struct container *container, struct shared_memory *shm)
{
	int ret;
	int rv = -1;

	/* Last task to start can stop the container process. */
	if (atomic_fetch_add(&shm->started_tasks, 1) == context.job.local_task_count - 1) {
		/* the enroot process must stay alive to keep the FUSE processes alive */
		if (!container->use_squashfuse) {
			ret = enroot_container_stop(shm->pid);
			if (ret < 0)
				goto fail;
		}

		shm->pid = -1;
		shm->ns_pid = -1;
	}

	rv = 0;

fail:
	return (rv);
}

int slurm_spank_enroot_task_init(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = -1;

	if (!context.enabled)
		return (0);

	if (context.user_init_rv != 0)
		return (context.user_init_rv);

	/* reload the job's environment in this context, to get PMIx variables */
	ret = job_get_env(sp, &context.job);
	if (ret < 0)
		goto fail;

	ret = enroot_start_once(&context.container, context.shm);
	if (ret < 0)
		goto fail;

	ret = container_get_namespaces(context.shm->ns_pid, &context.container);
	if (ret < 0) {
		slurm_error("pyxis: couldn't get container namespaces");
		goto fail;
	}

	ret = container_get_cwd(context.shm->pid, &context.container);
	if (ret < 0) {
		slurm_error("pyxis: couldn't get container directory");
		goto fail;
	}

	ret = spank_import_container_env(sp, context.shm->pid);
	if (ret < 0) {
		slurm_error("pyxis: couldn't read container environment");
		goto fail;
	}

	/* Ensure /bin and /sbin are in PATH for containers that don't have /bin in their PATH */

	if (pytorch_setup_needed(sp)) {
		ret = pytorch_setup(sp);
		if (ret < 0)
			goto fail;
	}

	spank_ensure_path_has_bin(sp);

	if (!context.job.privileged) {
		ret = setns(context.container.userns_fd, CLONE_NEWUSER);
		if (ret < 0) {
			slurm_error("pyxis: couldn't join user namespace: %s", strerror(errno));
			goto fail;
		}
	}

	if (context.container.cgroupns_fd >= 0) {
		ret = setns(context.container.cgroupns_fd, CLONE_NEWCGROUP);
		if (ret < 0) {
			slurm_error("pyxis: couldn't join cgroup namespace: %s", strerror(errno));
			goto fail;
		}
	}

	ret = setns(context.container.mntns_fd, CLONE_NEWNS);
	if (ret < 0) {
		slurm_error("pyxis: couldn't join mount namespace: %s", strerror(errno));
		goto fail;
	}

	if (context.container.ipcns_fd >= 0) {
		ret = setns(context.container.ipcns_fd, CLONE_NEWIPC);
		if (ret < 0) {
			slurm_error("pyxis: couldn't join IPC namespace: %s", strerror(errno));
			goto fail;
		}
	}

	if (context.container.utsns_fd >= 0) {
		ret = setns(context.container.utsns_fd, CLONE_NEWUTS);
		if (ret < 0) {
			slurm_error("pyxis: couldn't join UTS namespace: %s", strerror(errno));
			goto fail;
		}
	}

	if (context.container.netns_fd >= 0) {
		ret = setns(context.container.netns_fd, CLONE_NEWNET);
		if (ret < 0) {
			slurm_error("pyxis: couldn't join network namespace: %s", strerror(errno));
			goto fail;
		}
	}

	/* No need to chdir(root) + chroot(".") since enroot does a pivot_root. */
	if (context.args->workdir != NULL) {
		ret = chdir(context.args->workdir);
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to %s: %s", context.args->workdir, strerror(errno));
			goto fail;
		}
	} else {
		ret = chdir(context.container.cwd_path);
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to container cwd %s: %s", context.container.cwd_path, strerror(errno));
			goto fail;
		}
	}

	ret = container_run_task_prolog(sp, context.args->container_task_prolog);
	if (ret < 0) {
		slurm_error("pyxis: container task prolog failed");
		goto fail;
	}

	if (!context.job.privileged) {
		ret = seccomp_set_filter();
		if (ret < 0) {
			slurm_error("pyxis: seccomp filter failed: %s", strerror(errno));
			goto fail;
		}
	}

	ret = enroot_stop_once(&context.container, context.shm);
	if (ret < 0)
		goto fail;

	rv = 0;

fail:
	return (rv);
}

static int enroot_container_export(void)
{
	int ret;
	char path[PATH_MAX];

	if (context.container.save_path[0] == '/') {
		ret = snprintf(path, sizeof(path), "%s", context.container.save_path);
		if (ret < 0 || ret >= sizeof(path))
			return (-1);
	} else {
		if (context.job.cwd[0] == '\0') {
			slurm_error("pyxis: container export: relative path used, but job's cwd is unset");
			return (-1);
		}

		ret = snprintf(path, sizeof(path), "%s/%s", context.job.cwd, context.container.save_path);
		if (ret < 0 || ret >= sizeof(path))
			return (-1);
	}

	ret = enroot_exec_wait_ctx((char *const[]){ "enroot", "export", "-f", "-o", path, context.container.name, NULL });
	if (ret < 0) {
		enroot_print_log_ctx(true);
		return (-1);
	}

	return (0);
}

static int enroot_export(void)
{
	int ret;

	if (context.container.save_path == NULL)
		return (0);

	/* Check if job was interrupted before it fully started. */
	if (context.shm->started_tasks != context.job.local_task_count)
		return (0);

	ret = enroot_container_export();
	if (ret < 0)
		return (-1);

	slurm_spank_log("pyxis: exported container %s to %s", context.container.name, context.container.save_path);

	return (0);
}

static int enroot_cleanup(void)
{
	int ret;
	int rv = 0;

	/* Need to remove the temporary squashfs if the task was interrupted before cleanup. */
	if (context.container.use_enroot_import && context.container.squashfs_path != NULL)
		unlink(context.container.squashfs_path);

	if (context.container.use_importer) {
		ret = importer_exec_release(context.config.importer_path, context.job.uid, context.job.gid,
					    context.job.ngids, context.job.gids,
					    enroot_set_env);
		if (ret < 0) {
			slurm_info("pyxis: failed to call importer release");
			rv = -1;
		}
	}

	if (context.container.temporary_rootfs && !context.container.use_squashfuse) {
		slurm_info("pyxis: removing container filesystem: %s", context.container.name);

		ret = enroot_exec_wait_ctx((char *const[]){ "enroot", "remove", "-f", context.container.name, NULL });
		if (ret < 0) {
			slurm_info("pyxis: failed to remove container filesystem: %s", context.container.name);
			rv = -1;
		}
	}

	return (rv);
}

int slurm_spank_enroot_task_exit(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = 0;

	if (!context.enabled)
		return (0);

	if (context.shm == NULL)
		return (0);

	/* Last task to exit does the container export and/or container cleanup, if needed. */
	if (atomic_fetch_add(&context.shm->completed_tasks, 1) == context.job.local_task_count - 1) {
		ret = enroot_export();
		if (ret < 0) {
			slurm_error("pyxis: failed to export container %s to %s", context.container.name, context.container.save_path);
			rv = -1;
		}

		enroot_cleanup();
	}

	return (rv);
}

int pyxis_slurmstepd_enroot_exit(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = 0;

	free(context.container.name);
	free(context.container.squashfs_path);
	free(context.container.save_path);

	free(context.job.gids);

	if (context.job.environ != NULL) {
		for (int i = 0; context.job.environ[i] != NULL; ++i)
			free(context.job.environ[i]);
		free(context.job.environ);
	}

	xclose(context.container.userns_fd);
	xclose(context.container.mntns_fd);
	xclose(context.container.cgroupns_fd);
	xclose(context.container.netns_fd);
	xclose(context.container.ipcns_fd);
	xclose(context.container.utsns_fd);
	free(context.container.cwd_path);
	xclose(context.log_fd);

	ret = shm_destroy(context.shm);
	if (ret < 0) {
		slurm_error("pyxis: couldn't destroy shared memory: %s", strerror(errno));
		rv = -1;
	}

	pyxis_args_free();

	memset(&context, 0, sizeof(context));

	return (rv);
}
