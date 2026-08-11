/*
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Copyright (c) 2019-2024, NVIDIA CORPORATION. All rights reserved.
 */

#include <linux/limits.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <slurm/spank.h>

#include "common.h"
#include "config.h"
#include "args.h"
#include "seccomp_filter.h"
#include "podman.h"
#include "pyxis_slurmstepd.h"

struct container {
	char *name;
	char *image_ref;
	char *save_path;
	bool reuse_rootfs;
	bool reuse_ns;
	bool temporary_image;
	bool temporary_rootfs;
	int userns_fd;
	int mntns_fd;
	int cgroupns_fd;
	int cwd_fd;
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

static struct plugin_context context = {
	.enabled = false,
	.log_fd = -1,
	.config = { .runtime_path = { 0 } },
	.args = NULL,
	.job = {
		.uid = -1, .gid = -1, .privileged = false,
		.jobid = 0, .stepid = 0,
		.local_task_count = 0, .total_task_count = 0,
		.environ = NULL, .cwd = { 0 }
	},
	.container = {
		.name = NULL, .image_ref = NULL, .save_path = NULL,
		.reuse_rootfs = false, .reuse_ns = false, .temporary_image = false, .temporary_rootfs = false,
		.userns_fd = -1, .mntns_fd = -1, .cgroupns_fd = -1, .cwd_fd = -1
	},
	.user_init_rv = 0,
};

static bool pyxis_execute_entrypoint(void)
{
	return context.args->entrypoint == 1 || (context.args->entrypoint == -1 && context.config.execute_entrypoint == true);
}

int pyxis_slurmstepd_podman_init(spank_t sp, int ac, char **av)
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


/* As root, create the per-user runtime directory. */
static int podman_create_user_runtime_dir(void)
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

int pyxis_slurmstepd_podman_post_opt(spank_t sp, int ac, char **av)
{
	int ret;

	pyxis_args_check_environment_variables(sp);

	if (!pyxis_args_enabled())
		return (0);

	context.enabled = true;

	ret = job_get_info(sp, &context.job);
	if (ret < 0)
		return (-1);

	ret = podman_create_user_runtime_dir();
	if (ret < 0)
		return (-1);

	return (0);
}

static int podman_new_log(void)
{
	xclose(context.log_fd);

	/* We can use CLOEXEC here since we dup2(2) this file descriptor when needed. */
	context.log_fd = pyxis_memfd_create("podman-log", MFD_CLOEXEC);
	if (context.log_fd < 0)
		slurm_info("pyxis: couldn't create in-memory log file: %s", strerror(errno));

	return (context.log_fd);
}

/* We do not want to inherit any environment variable from slurmstepd, except PATH */


/*
 * List of environment variables that should not be passed from the Slurm job to podman.
 */

#define PYXIS_ENV_ENTRY(s) { s, sizeof(s) - 1 }
static const struct {
	const char *name;
	size_t len;
} podman_deny_env[] = {
	PYXIS_ENV_ENTRY("PATH="),
	PYXIS_ENV_ENTRY("LD_LIBRARY_PATH="),
	PYXIS_ENV_ENTRY("LD_PRELOAD="),
	PYXIS_ENV_ENTRY("SLURM_PROCID="),
	PYXIS_ENV_ENTRY("SLURM_LOCALID="),
	PYXIS_ENV_ENTRY("SLURM_TASK_PID="),
	PYXIS_ENV_ENTRY("PMIX_RANK="),
	PYXIS_ENV_ENTRY("PMI_FD="),
	PYXIS_ENV_ENTRY("PODMAN_"),
	PYXIS_ENV_ENTRY("CONTAINER_"),
	PYXIS_ENV_ENTRY("BUILDAH_"),
	{ NULL, 0 }
};
#undef PYXIS_ENV_ENTRY

static int try_import_env(char *string)
{
	for (int i = 0; podman_deny_env[i].name != NULL; ++i) {
		if (strncmp(string, podman_deny_env[i].name, podman_deny_env[i].len) == 0)
			return (0);
	}

	if (putenv(string) < 0)
		return (-1);

	return (0);
}

static int podman_import_job_env(char **env)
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

static int podman_set_env(void)
{
	int ret;
	char buf[PATH_MAX];
	const char *existing;
	struct stat st;

	if (slurm_clear_env() < 0)
		return (-1);

	if (podman_import_job_env(context.job.environ) < 0)
		return (-1);

	/*
	 * Preserve a session runtime directory only when it is a secure directory
	 * owned by the job user. Otherwise use the per-user Pyxis runtime directory.
	 */
	existing = getenv("XDG_RUNTIME_DIR");
	if (existing != NULL && existing[0] == '/' &&
	    stat(existing, &st) == 0 && S_ISDIR(st.st_mode) &&
	    st.st_uid == context.job.uid &&
	    (st.st_mode & (S_IRWXG | S_IRWXO)) == 0 &&
	    (st.st_mode & S_IRWXU) == S_IRWXU)
		return (0);

	ret = snprintf(buf, sizeof(buf), "%s/%u",
		       context.config.runtime_path, context.job.uid);
	if (ret < 0 || (size_t)ret >= sizeof(buf)) {
		slurm_error("pyxis: XDG_RUNTIME_DIR path is too long");
		return (-1);
	}

	if (setenv("XDG_RUNTIME_DIR", buf, 1) < 0) {
		slurm_error("pyxis: setenv XDG_RUNTIME_DIR: %s", strerror(errno));
		return (-1);
	}

	return (0);
}

static int podman_set_env_cb(void)
{
	return podman_set_env();
}

static int podman_exec_wait_ctx(char *const argv[])
{
	return podman_exec_wait(context.job.uid, context.job.gid, context.job.ngids, context.job.gids, podman_new_log(), podman_set_env_cb, argv);
}

static FILE *podman_exec_output_ctx(char *const argv[])
{
	return podman_exec_output(context.job.uid, context.job.gid, context.job.ngids, context.job.gids, podman_set_env_cb, argv);
}

/*
 * Read a PID value from a FILE that may contain podman warning/diagnostic
 * lines on stderr (merged with stdout by podman_exec_output_ctx).
 * Scans lines looking for one that parses fully as a valid pid_t via strtoul.
 * Returns the PID on success, or -1 if no valid PID line is found.
 */
static pid_t read_pid_from_output(FILE *fp)
{
	char *line = NULL;
	pid_t result = -1;

	while ((line = get_line_from_file(fp)) != NULL) {
		char *endptr;
		unsigned long n;
		pid_t parsed;

		if (line[0] < '0' || line[0] > '9') {
			free(line);
			continue;
		}

		errno = 0;
		n = strtoul(line, &endptr, 10);
		parsed = (pid_t)n;

		if (errno == 0 && endptr != line &&
		    (*endptr == '\0' || *endptr == '\n') &&
		    parsed >= 0 && (unsigned long)parsed == n) {
			result = parsed;
			free(line);
			break;
		}
		free(line);
	}

	return result;
}
static void podman_print_log_ctx(bool error)
{
	if (context.log_fd >= 0) {
		podman_print_log(context.log_fd, error);
		xclose(context.log_fd);
		context.log_fd = -1;
	}
}

/*
 * Returns -1 if an error occurs.
 * Returns 0 and set *pid==-1 if container doesn't exist.
 * Returns 0 and set *pid==0 if container exists but is not running.
 * Returns 0 and set *pid>0 (the container PID) if the container exists and is running.
 */
static int podman_container_get(const char *name, pid_t *pid)
{
	FILE *fp;

	if (name == NULL || strlen(name) == 0 || pid == NULL)
		return (-1);

	*pid = -1;

	/*
	 * Use "podman ps" with a name filter instead of "podman inspect".
	 * podman ps returns empty output (not an error) when no container matches,
	 * avoiding noisy exit-code-125 errors for the normal "not found" case.
	 * Format outputs the container PID (0 if not running).
	 */
	char filter[256];
	snprintf(filter, sizeof(filter), "name=^%s$", name);

	fp = podman_exec_output_ctx((char *const[]){ "podman", "ps", "-a",
	                            "--filter", filter, "--format",
	                            "{{.Pid}}", NULL });
	if (fp == NULL)
		return (-1);

	*pid = read_pid_from_output(fp);
	fclose(fp);

	if (*pid < 0) {
		/* No valid PID line found — treat as "container not found" */
		*pid = -1;
		return (0);
	}

	/* pid == 0 means container exists but is not running */
	if (*pid == 0)
		return (0);

	return (0);
}
static const char *container_deny_env[] = {
	"LANG",
	"LANGUAGE",
	"LC_ALL",
	NULL
};

/*
 * Per-task environment variables that must not be imported from the container
 * process.  The container's init process (sleep infinity) inherits its env
 * from task 0; importing these into subsequent tasks would clobber their
 * unique per-task values (e.g. PMI_RANK, SLURM_PROCID).
 */
static const char *container_skip_env[] = {
	"PMI_FD",
	"PMI_RANK",
	"PMI_SIZE",
	"PMI_JOBID",
	"SLURM_PROCID",
	"SLURM_LOCALID",
	"SLURM_TASK_PID",
	"SLURM_GTIDS",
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
		int skip = 0;

		value = proc_environ + i;
		key = strsep(&value, "=");

		/* Never import per-task variables from the container */
		for (int j = 0; container_skip_env[j] != NULL; ++j) {
			if (strcmp(key, container_skip_env[j]) == 0) {
				skip = 1;
				break;
			}
		}
		if (skip) {
			i += strlen(key) + 1 + strlen(value) + 1;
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

static int podman_container_pull(void)
{
	int ret;
	char *docker_uri = NULL;

	if (context.container.image_ref != NULL) {
		/* Image already available (local path or already pulled) */
		return (0);
	}

	if (strspn(context.args->image, "./") > 0) {
		/* Local image path, use directly */
		context.container.image_ref = strdup(context.args->image);
		return (context.container.image_ref != NULL ? 0 : -1);
	}

	/* Build docker:// URI if not already present */
	if (strncmp(context.args->image, "docker://", 9) == 0) {
		docker_uri = strdup(context.args->image);
	} else {
		char *image = strdup(context.args->image);
		if (image == NULL) return (-1);
		/* Replace '#' with '/' for enroot URI compat */
		char *hash = strchr(image, '#');
		if (hash) *hash = '/';
		ret = xasprintf(&docker_uri, "docker://%s", image);
		free(image);
		if (ret < 0) return (-1);
	}

	slurm_info("pyxis: pulling container image: %s", docker_uri);

	ret = podman_exec_wait_ctx((char *const[]){ "podman", "pull", docker_uri, NULL });
	if (ret < 0) {
		slurm_error("pyxis: couldn't pull image %s", docker_uri);
		podman_print_log_ctx(true);
		free(docker_uri);
		return (-1);
	}

	slurm_info("pyxis: pulled container image: %s", docker_uri);

	/* Store image reference for podman run (strip docker:// prefix) */
	if (strncmp(docker_uri, "docker://", 9) == 0)
		context.container.image_ref = strdup(docker_uri + 9);
	else
		context.container.image_ref = strdup(docker_uri);

	context.container.temporary_image = true;
	free(docker_uri);
	return (context.container.image_ref != NULL ? 0 : -1);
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

	rv = 0;

fail:
	return (rv);
}

static int container_get_cwd(pid_t pid, struct container *container)
{
	int ret;
	char path[PATH_MAX];

	ret = snprintf(path, sizeof(path), "/proc/%d/cwd", pid);
	if (ret < 0 || ret >= sizeof(path))
		return (-1);

	container->cwd_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (container->cwd_fd < 0) {
		slurm_verbose("pyxis: couldn't open cwd fd: %s", strerror(errno));
		return (-1);
	}

	return (0);
}

static int podman_build_run_argv(char ***argv_out, int *argc_out)
{
	/* Build: podman run -d --name <name> [options] <image> sleep infinity */
	int ret;
	int argc = 0;
	int capacity = 64;
	int n_allocs = 0;
	int allocs_cap = 32;
	char **allocs = calloc(allocs_cap, sizeof(char *));
	char **argv = calloc(capacity, sizeof(char *));
	if (argv == NULL || allocs == NULL) { free(argv); free(allocs); return (-1); }

	#define ADD_ARG(a) do { if (argc >= capacity - 1) { capacity *= 2; char **tmp = realloc(argv, capacity * sizeof(char*)); if (tmp == NULL) goto fail; argv = tmp; } argv[argc++] = (a); } while(0)
	#define ADD_ALLOC_ARG(a) do { char *_p = (a); if (_p) { if (n_allocs >= allocs_cap) { allocs_cap *= 2; char **_t = realloc(allocs, allocs_cap * sizeof(char*)); if (_t == NULL) { free(_p); goto fail; } allocs = _t; } allocs[n_allocs++] = _p; ADD_ARG(_p); } } while(0)

	ADD_ARG("podman");
	ADD_ARG("run");
	ADD_ARG("-d");
	ADD_ARG("--name");
	ADD_ARG(context.container.name);

	/* User namespace: keep host UID/GID mapping */
	ADD_ARG("--userns=keep-id");

	/*
	 * Preserve supplementary GIDs for file access on bind-mounted volumes.
	 * The fork child calls setgroups() before setregid/setreuid (see podman.c),
	 * giving the process the job's supplementary groups.  The annotation tells
	 * crun to skip its internal setgroups() call, preserving those inherited
	 * groups in the container process.  This enables group-based file access
	 * on bind-mounted host directories.
	 * See: redhat.com/en/blog/supplemental-groups-podman-containers
	 */
	ADD_ARG("--annotation=run.oci.keep_original_groups=1");
	/*
	 * Share the host PID namespace so that /proc inside the container shows
	 * host PIDs. This makes /proc/self work correctly for setns'd tasks and
	 * is essential for MPIR proctable correctness, the task's host PID must
	 * be visible in /proc for tools that read /proc/<pid>/exe.
	 */
	ADD_ARG("--pid=host");

	/* Host network namespace, required for Cray PMI / libfabric CXI provider */
	ADD_ARG("--network=host");

	/* Host IPC namespace, required for Cray MPICH shared memory transport */
	ADD_ARG("--ipc=host");

	/* Shared memory for inter-rank IPC */
	ADD_ARG("-v");
	ADD_ARG("/dev/shm:/dev/shm");

	/* Additional runtime arguments, including hardware device passthrough. */
	if (context.args->no_hw != 1) {
		const char *script = context.config.backend_args_script[0]
			? context.config.backend_args_script
			: default_backend_args_script(BACKEND_PODMAN);
		char **backend_args = NULL;
		size_t backend_args_len = 0;

		if (run_backend_args_script(script, &backend_args, &backend_args_len) == 0) {
			for (size_t i = 0; i < backend_args_len; i++)
				ADD_ALLOC_ARG(backend_args[i]);
			free(backend_args);
		}
	}

	/* Extra per-job runtime args from --container-run-args */
	for (size_t i = 0; i < context.args->run_args_len; i++)
		ADD_ALLOC_ARG(strdup(context.args->run_args[i]));

	if (context.args->mount_home == 0) {
		/* User explicitly requested no home mount, nothing extra needed,
		   Podman doesn't mount home by default in detached mode */
	} else if (context.args->mount_home == 1) {
		char *home = getenv("HOME");
		if (home != NULL) {
			char *mount_arg = NULL;
			xasprintf(&mount_arg, "%s:%s", home, home);
			if (mount_arg) {
				ADD_ARG("-v");
				ADD_ALLOC_ARG(mount_arg);
			}
		}
	}

	/* Writable is default for Podman (CoW layer), but if user wants read-only: */
	if (context.args->writable == 0) {
		ADD_ARG("--read-only");
	}

	/* Bind mounts */
	ret = validate_mount_sources(context.args->mounts, context.args->mounts_len);
	if (ret < 0)
		goto fail;

	for (int i = 0; i < context.args->mounts_len; ++i) {
		const struct mount_entry *m = &context.args->mounts[i];
		char *mount_arg = NULL;

		if (m->target != NULL) {
			xasprintf(&mount_arg, "%s:%s", m->source, m->target);
		} else {
			xasprintf(&mount_arg, "%s:%s", m->source, m->source);
		}
		if (mount_arg) {
			ADD_ARG("-v");
			ADD_ALLOC_ARG(mount_arg);
		}
	}

	/* Environment variables from job.
	 * Skip PATH and LD_LIBRARY_PATH so the container uses the image's
	 * defaults (or values set by the backend args script).
	 * Both are read back via spank_import_container_env()
	 * and merged with the job environment for the task exec.
	 */
	if (context.job.environ != NULL) {
		for (int i = 0; context.job.environ[i] != NULL; ++i) {
			if (strncmp(context.job.environ[i], "PATH=", 5) == 0)
				continue;
			if (strncmp(context.job.environ[i], "LD_LIBRARY_PATH=", 16) == 0)
				continue;
			ADD_ARG("-e");
			ADD_ARG(context.job.environ[i]);
		}
	}

	/* Image reference */
	ADD_ARG(context.container.image_ref);

	/* Keep container alive — use absolute path since job env may override PATH */
	ADD_ARG("/bin/sleep");
	ADD_ARG("infinity");

	ADD_ARG(NULL);
	#undef ADD_ARG
	#undef ADD_ALLOC_ARG

	*argv_out = argv;
	*argc_out = argc;
	free(allocs);
	return (0);

fail:
	for (int i = 0; i < n_allocs; i++)
		free(allocs[i]);
	free(allocs);
	free(argv);
	return (-1);
}

static pid_t podman_container_start(void)
{
	int ret;
	pid_t pid = -1;
	char **argv = NULL;
	int argc = 0;
	FILE *fp;

	slurm_info("pyxis: starting container: %s", context.container.name);

	ret = podman_build_run_argv(&argv, &argc);
	if (ret < 0) {
		slurm_error("pyxis: couldn't build podman run command");
		return (-1);
	}

	ret = podman_exec_wait_ctx(argv);
	free(argv);
	if (ret < 0) {
		slurm_error("pyxis: couldn't start podman container %s", context.container.name);
		podman_print_log_ctx(true);
		return (-1);
	}

	/* Get the container's init PID */
	fp = podman_exec_output_ctx((char *const[]){ "podman", "inspect", "--format",
	                            "{{.State.Pid}}", context.container.name, NULL });
	if (fp == NULL) {
		slurm_error("pyxis: couldn't inspect container %s for PID", context.container.name);
		return (-1);
	}

	pid = read_pid_from_output(fp);
	fclose(fp);

	if (pid <= 0) {
		slurm_error("pyxis: couldn't get PID for container %s", context.container.name);
		return (-1);
	}

	slurm_info("pyxis: started podman container %s with PID %d", context.container.name, pid);

	/* The container PID is our namespace PID */
	context.shm->ns_pid = pid;

	return (pid);
}

static int podman_container_stop(void)
{
	int ret;

	if (context.container.name == NULL)
		return (-1);

	ret = podman_exec_wait_ctx((char *const[]){ "podman", "stop", "-t", "5",
	                           context.container.name, NULL });
	if (ret < 0) {
		slurm_error("pyxis: couldn't stop podman container %s", context.container.name);
		/* Try force remove */
	}

	ret = podman_exec_wait_ctx((char *const[]){ "podman", "rm", "-f",
	                           context.container.name, NULL });
	if (ret < 0) {
		slurm_error("pyxis: couldn't remove podman container %s", context.container.name);
		return (-1);
	}

	return (0);
}
int slurm_spank_podman_user_init(spank_t sp, int ac, char **av)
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

	if (context.args->entrypoint == 1) {
		slurm_error("pyxis: --container-entrypoint is not supported by the podman backend");
		goto fail;
	}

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

		ret = podman_container_get(container_name, &pid);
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
			context.shm->pid = pid;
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
			/* Local image path, use directly as image_ref */
			if (strnlen(context.args->image, PATH_MAX) >= PATH_MAX)
				goto fail;

			context.container.image_ref = strdup(context.args->image);
		} else {
			/* Store image name; podman_container_pull() will handle pulling */
			context.container.image_ref = strdup(context.args->image);
			if (context.container.image_ref == NULL)
				goto fail;
			context.container.temporary_image = true;
		}
	}

	if (context.container.reuse_ns && context.args->mounts_len > 0) {
		slurm_spank_log("pyxis: ignoring --container-mounts when attaching to a running container");
		remove_all_mounts();
	}

	if (context.args->container_save != NULL)
		context.container.save_path = strdup(context.args->container_save);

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
static int podman_start_once(struct container *container, struct shared_memory *shm)
{
	int ret;
	int rv = -1;

	if (pthread_mutex_lock(&shm->mutex) == EOWNERDEAD) {
		pthread_mutex_consistent(&shm->mutex);
		shm->pid = -1;
		shm->ns_pid = -1;
		goto fail;
	}

	shm->init_tasks += 1;

	/* The first task will pull and start the podman container */
	if (shm->init_tasks == 1) {
		if (!container->reuse_rootfs) {
			ret = podman_container_pull();
			if (ret < 0)
				goto fail;
		}
		if (!container->reuse_ns) {
			if (container->reuse_rootfs) {
				/* Container exists but is stopped — restart it */
				slurm_info("pyxis: restarting existing container: %s", context.container.name);
				ret = podman_exec_wait_ctx((char *const[]){ "podman", "start", context.container.name, NULL });
				if (ret < 0) {
					slurm_error("pyxis: couldn't restart podman container %s", context.container.name);
					goto fail;
				}
				/* Get PID of restarted container */
				ret = podman_container_get(context.container.name, &shm->pid);
				if (ret < 0 || shm->pid <= 0) {
					slurm_error("pyxis: couldn't get PID of restarted container %s", context.container.name);
					goto fail;
				}
				shm->ns_pid = shm->pid;
			} else {
				shm->pid = podman_container_start();
				shm->ns_pid = shm->pid;
			}
		}
	}

	if (shm->pid < 0 || shm->ns_pid < 0)
		goto fail;

	rv = 0;

fail:
	pthread_mutex_unlock(&shm->mutex);

	return (rv);
}

static int podman_stop_once(struct shared_memory *shm)
{
	/* Increment started_tasks counter; no SIGCONT needed for Podman containers. */
	atomic_fetch_add(&shm->started_tasks, 1);

	return (0);
}


int slurm_spank_podman_task_init(spank_t sp, int ac, char **av)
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

	ret = podman_start_once(&context.container, context.shm);
	if (ret < 0) {
		slurm_error("pyxis: couldn't start container");
		if (pyxis_execute_entrypoint())
			slurm_error("pyxis: if the image has an unusual entrypoint, try using --no-container-entrypoint");
		goto fail;
	}

	ret = container_get_namespaces(context.shm->ns_pid, &context.container);
	if (ret < 0) {
		slurm_error("pyxis: couldn't get container namespaces");
		goto fail;
	}


	ret = container_get_cwd(context.shm->pid, &context.container);
	if (ret < 0) {
		/* Rootless podman: root can't access /proc/<pid>/cwd across user namespaces.
		 * Fall back to chdir("/") after joining the mount namespace. */
		slurm_info("pyxis: couldn't get container directory (rootless), will use /");
	}

	ret = spank_import_container_env(sp, context.shm->pid);
	if (ret < 0) {
		slurm_error("pyxis: couldn't read container environment");
		goto fail;
	}

	spank_ensure_path_has_bin(sp);

	/* Podman resolves the script before entering the container namespaces. */
	if (context.config.task_env_script[0] != '\0')
		run_task_env_script(sp, context.config.task_env_script);

	if (pytorch_setup_needed(sp)) {
		ret = pytorch_setup(sp);
		if (ret < 0)
			goto fail;
	}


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
			slurm_info("pyxis: couldn't join cgroup namespace (non-fatal): %s", strerror(errno));
		}
	}

	ret = setns(context.container.mntns_fd, CLONE_NEWNS);
	if (ret < 0) {
		slurm_error("pyxis: couldn't join mount namespace: %s", strerror(errno));
		goto fail;
	}

	/* No need to chdir(root) + chroot(".") since podman does a pivot_root. */
	if (context.args->workdir != NULL) {
		ret = chdir(context.args->workdir);
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to %s: %s", context.args->workdir, strerror(errno));
			goto fail;
		}
	} else if (context.container.cwd_fd >= 0) {
		ret = fchdir(context.container.cwd_fd);
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to container cwd: %s", strerror(errno));
			goto fail;
		}
	} else {
		/* cwd_fd not available (rootless podman), use root of container */
		ret = chdir("/");
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to /: %s", strerror(errno));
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

	ret = podman_stop_once(context.shm);
	if (ret < 0)
		goto fail;

	rv = 0;

fail:
	return (rv);
}

static int podman_container_export(void)
{
	int ret;
	char path[PATH_MAX];

	if (context.container.save_path[0] == '/') {
		if (memccpy(path, context.container.save_path, '\0', sizeof(path)) == NULL)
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

	ret = podman_exec_wait_ctx((char *const[]){ "podman", "export", "-o", path, context.container.name, NULL });
	if (ret < 0) {
		podman_print_log_ctx(true);
		return (-1);
	}

	return (0);
}

static int podman_export(void)
{
	int ret;

	if (context.container.save_path == NULL)
		return (0);

	/* Check if job was interrupted before it fully started. */
	if (context.shm->started_tasks != context.job.local_task_count)
		return (0);

	ret = podman_container_export();
	if (ret < 0)
		return (-1);

	slurm_spank_log("pyxis: exported container %s to %s", context.container.name, context.container.save_path);

	return (0);
}

int slurm_spank_podman_task_exit(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = -1;

	if (!context.enabled)
		return (0);

	rv = 0;
	/* Last task to exit does the container export and/or container cleanup, if needed. */
	if (atomic_fetch_add(&context.shm->completed_tasks, 1) == context.job.local_task_count - 1) {
		ret = podman_export();
		if (ret < 0) {
			slurm_error("pyxis: failed to export container %s to %s", context.container.name, context.container.save_path);
			rv = -1;
		}

		/* Podman does not auto-remove pulled images; users must manage image lifecycle. */
		if (context.container.temporary_image && context.container.image_ref != NULL) {
			slurm_info("pyxis: temporary image %s was not removed (user must run 'podman rmi' manually)", context.container.image_ref);
		}

		if (context.container.temporary_rootfs) {
			slurm_info("pyxis: removing container: %s", context.container.name);

			ret = podman_container_stop();
			if (ret < 0)
				slurm_info("pyxis: failed to remove container: %s", context.container.name);
		}

	}

	return (rv);
}

int pyxis_slurmstepd_podman_exit(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = 0;

	free(context.container.name);
	free(context.container.image_ref);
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
	xclose(context.container.cwd_fd);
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
