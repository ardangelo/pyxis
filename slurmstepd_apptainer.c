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
#include <unistd.h>

#include <slurm/spank.h>

#include "common.h"
#include "config.h"
#include "args.h"
#include "seccomp_filter.h"
#include "apptainer.h"
#include "pyxis_slurmstepd.h"

struct container {
	char *name;
	char *image_path;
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
		.name = NULL, .image_path = NULL, .save_path = NULL,
		.reuse_rootfs = false, .reuse_ns = false, .temporary_image = false, .temporary_rootfs = false,
		.userns_fd = -1, .mntns_fd = -1, .cgroupns_fd = -1, .cwd_fd = -1
	},
	.user_init_rv = 0,
};

int pyxis_slurmstepd_apptainer_init(spank_t sp, int ac, char **av)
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


/* As root, create the per-user runtime directory where temporary SIF images are stored. */
static int apptainer_create_user_runtime_dir(void)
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

int pyxis_slurmstepd_apptainer_post_opt(spank_t sp, int ac, char **av)
{
	int ret;

	if (!pyxis_args_enabled())
		return (0);

	context.enabled = true;

	ret = job_get_info(sp, &context.job);
	if (ret < 0)
		return (-1);

	ret = apptainer_create_user_runtime_dir();
	if (ret < 0)
		return (-1);

	return (0);
}

static int apptainer_new_log(void)
{
	xclose(context.log_fd);

	/* We can use CLOEXEC here since we dup2(2) this file descriptor when needed. */
	context.log_fd = pyxis_memfd_create("apptainer-log", MFD_CLOEXEC);
	if (context.log_fd < 0)
		slurm_info("pyxis: couldn't create in-memory log file: %s", strerror(errno));

	return (context.log_fd);
}

/* We do not want to inherit any environment variable from slurmstepd, except PATH */


/*
 * List of environment variables that should not be passed from the Slurm job to Apptainer.
 */

#define PYXIS_ENV_ENTRY(s) { s, sizeof(s) - 1 }
static const struct {
	const char *name;
	size_t len;
} apptainer_deny_env[] = {
	PYXIS_ENV_ENTRY("PATH="),
	PYXIS_ENV_ENTRY("LD_LIBRARY_PATH="),
	PYXIS_ENV_ENTRY("LD_PRELOAD="),
	PYXIS_ENV_ENTRY("SLURM_PROCID="),
	PYXIS_ENV_ENTRY("SLURM_LOCALID="),
	PYXIS_ENV_ENTRY("SLURM_TASK_PID="),
	PYXIS_ENV_ENTRY("PMIX_RANK="),
	PYXIS_ENV_ENTRY("PMI_FD="),
	PYXIS_ENV_ENTRY("APPTAINER_BIND="),
	PYXIS_ENV_ENTRY("APPTAINER_HOME="),
	PYXIS_ENV_ENTRY("APPTAINER_CACHEDIR="),
	PYXIS_ENV_ENTRY("APPTAINER_TMPDIR="),
	PYXIS_ENV_ENTRY("APPTAINER_CONFIGDIR="),
	PYXIS_ENV_ENTRY("SINGULARITY_BIND="),
	PYXIS_ENV_ENTRY("SINGULARITY_HOME="),
	PYXIS_ENV_ENTRY("SINGULARITY_CACHEDIR="),
	PYXIS_ENV_ENTRY("SINGULARITY_TMPDIR="),
	{ NULL, 0 }
};
#undef PYXIS_ENV_ENTRY

static int try_import_env(char *string)
{
	for (int i = 0; apptainer_deny_env[i].name != NULL; ++i) {
		if (strncmp(string, apptainer_deny_env[i].name, apptainer_deny_env[i].len) == 0)
			return (0);
	}

	if (putenv(string) < 0)
		return (-1);

	return (0);
}

static int apptainer_import_job_env(char **env)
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

static int apptainer_set_env(void)
{
	if (slurm_clear_env() < 0)
		return (-1);

	if (apptainer_import_job_env(context.job.environ) < 0)
		return (-1);

	/*
	 * Apptainer uses CLI flags (--no-home, --fakeroot, --writable) rather than
	 * environment variables for these options. The flags are passed in
	 * apptainer_container_start(). We just need a clean environment here.
	 */

	return (0);
}

static int apptainer_exec_wait_ctx(char *const argv[])
{
	return apptainer_exec_wait(context.job.uid, context.job.gid, apptainer_new_log(), apptainer_set_env, argv);
}

static FILE *apptainer_exec_output_ctx(char *const argv[])
{
	return apptainer_exec_output(context.job.uid, context.job.gid, apptainer_set_env, argv);
}

static void apptainer_print_log_ctx(bool error)
{
	if (context.log_fd >= 0) {
		apptainer_print_log(context.log_fd, error);
		xclose(context.log_fd);
		context.log_fd = -1;
	}
}

/*
 * Check if an Apptainer instance exists and get its PID.
 * Returns -1 on error.
 * Returns 0 and set *pid==-1 if instance doesn't exist.
 * Returns 0 and set *pid>0 (the instance PID) if the instance is running.
 *
 * Parses JSON output from `apptainer instance list -j`.
 */
static int apptainer_container_get(const char *name, pid_t *pid)
{
	FILE *fp;
	struct apptainer_instance *instances = NULL;
	int n = 0;
	int rv = -1;

	if (name == NULL || strlen(name) == 0 || pid == NULL)
		return (-1);

	*pid = -1;

	fp = apptainer_exec_output_ctx((char *const[]){ "apptainer", "instance", "list", "-j", NULL });
	if (fp == NULL) {
		slurm_error("pyxis: couldn't get list of apptainer instances");
		return (-1);
	}

	if (apptainer_parse_instances(fp, context.job.uid, context.job.gid,
				      &instances, &n) < 0) {
		fclose(fp);
		return (-1);
	}
	fclose(fp);

	for (int i = 0; i < n; i++) {
		if (strcmp(instances[i].name, name) == 0) {
			if (instances[i].pid > 0)
				*pid = instances[i].pid;
			break;
		}
	}

	free(instances);
	rv = 0;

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

static int apptainer_container_create(void)
{
	int ret;
	char *docker_uri = NULL;
	int rv = -1;

	if (context.container.temporary_image) {
		if (strncmp("docker://", context.args->image, sizeof("docker://") - 1) == 0) {
			docker_uri = strdup(context.args->image);
			if (docker_uri == NULL)
				goto fail;
		} else {
			/*
			 * Translate enroot-style URIs to Apptainer docker:// URIs.
			 * Enroot uses REGISTRY#IMAGE:TAG; Apptainer uses docker://REGISTRY/IMAGE:TAG
			 */
			char *image_copy = strdup(context.args->image);
			if (image_copy == NULL)
				goto fail;
			/* Replace '#' with '/' if present (enroot URI compat) */
			for (char *p = image_copy; *p; p++) {
				if (*p == '#') { *p = '/'; break; }
			}
			ret = xasprintf(&docker_uri, "docker://%s", image_copy);
			free(image_copy);
			if (ret < 0)
				goto fail;
		}

		if (context.job.total_task_count == 0 || context.job.total_task_count == 1)
			slurm_spank_log("pyxis: pulling container image: %s", context.args->image);

		ret = apptainer_exec_wait_ctx((char *const[]){ "apptainer", "pull", "--force",
							       context.container.image_path, docker_uri, NULL });
		if (ret < 0) {
			slurm_error("pyxis: failed to pull container image");
			apptainer_print_log_ctx(true);
			goto fail;
		}
		slurm_spank_log("pyxis: pulled container image: %s", context.args->image);
	}

	rv = 0;

fail:
	free(docker_uri);

	return (rv);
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
		slurm_error("pyxis: couldn't open cwd fd: %s", strerror(errno));
		return (-1);
	}

	return (0);
}

/*
 * Build the argv for `apptainer instance start`.
 * Translates Pyxis options (mounts, home, fakeroot, writable, env) into
 * Apptainer CLI flags.
 */
static int apptainer_build_instance_argv(char ***argv_out, int *argc_out)
{
	char **argv = NULL;
	int argc = 0;
	int capacity = 32;
	int ret;

	argv = calloc(capacity, sizeof(char *));
	if (argv == NULL)
		return (-1);

#define ADD_ARG(s) do { \
	if (argc >= capacity - 1) { \
		capacity *= 2; \
		char **tmp = realloc(argv, capacity * sizeof(char *)); \
		if (tmp == NULL) goto fail; \
		argv = tmp; \
	} \
	argv[argc++] = (s); \
} while(0)

	ADD_ARG("apptainer");
	ADD_ARG("instance");
	ADD_ARG("start");

	/* Home mount control */
	if (context.args->mount_home == 0)
		ADD_ARG("--no-home");

	/* Fakeroot (remap root) */
	if (context.args->remap_root == 1)
		ADD_ARG("--fakeroot");

	/* Writable */
	if (context.args->writable == 1)
		ADD_ARG("--writable-tmpfs");

	/*
	 * Bind-mount the host's /proc over the container's /proc so that
	 * host PIDs are visible.  Apptainer instances use a private PID
	 * namespace, so after setns(mntns) the task process (which has a
	 * host PID) cannot resolve /proc/self/exe against the container's
	 * procfs.  This is the Apptainer equivalent of Podman's --pid=host
	 * and is essential for MPIR proctable correctness and tools like
	 * clang/hipcc that locate their install path via /proc/self/exe.
	 */
	ADD_ARG("--bind");
	ADD_ARG("/proc:/proc");

	/* Apptainer does not need HW passthrough: host devtmpfs is
	 * propagated via shared mount propagation without MNT_NODEV.
	 * --container-no-hw is accepted for API consistency but is a no-op. */

	/* Extra per-job runtime args from --container-run-args */
	for (size_t i = 0; i < context.args->run_args_len; i++)
		ADD_ARG(strdup(context.args->run_args[i]));

	/* Bind mounts */
	ret = validate_mount_sources(context.args->mounts, context.args->mounts_len);
	if (ret < 0)
		goto fail;

	for (int i = 0; i < context.args->mounts_len; ++i) {
		const struct mount_entry *m = &context.args->mounts[i];
		char *bind_arg = NULL;

		if (m->target != NULL && strcmp(m->source, m->target) != 0)
			ret = xasprintf(&bind_arg, "%s:%s", m->source, m->target);
		else
			ret = xasprintf(&bind_arg, "%s", m->source);
		if (ret < 0)
			goto fail;

		ADD_ARG("--bind");
		ADD_ARG(bind_arg);
	}

	/* Environment variables for entrypoint */
	for (int i = 0; i < context.args->env_vars_len; ++i) {
		char *env_val = getenv(context.args->env_vars[i]);
		if (env_val != NULL) {
			char *env_arg = NULL;
			ret = xasprintf(&env_arg, "%s=%s", context.args->env_vars[i], env_val);
			if (ret < 0)
				goto fail;
			ADD_ARG("--env");
			ADD_ARG(env_arg);
		}
	}

	/* Image path */
	ADD_ARG(context.container.image_path);

	/* Instance name */
	ADD_ARG(context.container.name);

	ADD_ARG(NULL);

#undef ADD_ARG

	*argv_out = argv;
	*argc_out = argc;
	return (0);

fail:
	free(argv);
	return (-1);
}

static pid_t apptainer_container_start(void)
{
	int ret;
	char **inst_argv = NULL;
	int inst_argc = 0;
	pid_t inst_pid = -1;
	pid_t rv = -1;

	slurm_info("pyxis: starting apptainer instance: %s", context.container.name);

	ret = apptainer_build_instance_argv(&inst_argv, &inst_argc);
	if (ret < 0) {
		slurm_error("pyxis: couldn't build apptainer instance start argv");
		goto fail;
	}

	/*
	 * Start the Apptainer instance. Unlike Enroot's start+SIGSTOP pattern,
	 * Apptainer instance start returns immediately and the instance runs
	 * as a daemon process (appinit/sinit).
	 */
	ret = apptainer_exec_wait_ctx(inst_argv);
	if (ret < 0) {
		slurm_error("pyxis: failed to start apptainer instance");
		apptainer_print_log_ctx(true);
		goto fail;
	}

	/* Discover the instance PID from `apptainer instance list -j` */
	ret = apptainer_container_get(context.container.name, &inst_pid);
	if (ret < 0 || inst_pid <= 0) {
		slurm_error("pyxis: couldn't find PID for apptainer instance %s", context.container.name);
		goto fail;
	}

	slurm_info("pyxis: apptainer instance %s started with PID %d", context.container.name, inst_pid);
	rv = inst_pid;

fail:
	if (rv == -1)
		apptainer_print_log_ctx(true);
	free(inst_argv);

	return (rv);
}

static int apptainer_container_stop(void)
{
	int ret;

	if (context.container.name == NULL)
		return (-1);

	ret = apptainer_exec_wait_ctx((char *const[]){ "apptainer", "instance", "stop",
						       context.container.name, NULL });
	if (ret < 0) {
		slurm_error("pyxis: couldn't stop apptainer instance %s", context.container.name);
		return (-1);
	}

	return (0);
}
int slurm_spank_apptainer_user_init(spank_t sp, int ac, char **av)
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

		ret = apptainer_container_get(container_name, &pid);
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
			pid = -1;

		if (pid > 0) {
			slurm_info("pyxis: reusing existing apptainer instance namespaces");
			context.shm->ns_pid = pid;
			context.container.reuse_ns = true;
			context.container.reuse_rootfs = true;
		} else if (context.args->image == NULL) {
			slurm_error("pyxis: error: an instance with name \"%s\" does not exist, and --container-image is not set",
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
			/* Assume `image` is a path to a SIF or squashfs file. */
			if (strnlen(context.args->image, PATH_MAX) >= PATH_MAX)
				goto fail;

			context.container.image_path = strdup(context.args->image);
		} else {
			ret = xasprintf(&context.container.image_path, "%s/%u/%u.%u.sif",
					context.config.runtime_path, context.job.uid, context.job.jobid, context.job.stepid);
			if (ret < 0 || ret >= PATH_MAX)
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
static int apptainer_start_once(struct container *container, struct shared_memory *shm)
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

	/* The first task will pull the image and start the Apptainer instance */
	if (shm->init_tasks == 1) {
		if (!container->reuse_rootfs) {
			ret = apptainer_container_create();
			if (ret < 0)
				goto fail;
		}
		shm->pid = apptainer_container_start();

		if (!container->reuse_ns)
			shm->ns_pid = shm->pid;
	}

	if (shm->pid < 0 || shm->ns_pid < 0)
		goto fail;

	rv = 0;

fail:
	pthread_mutex_unlock(&shm->mutex);

	return (rv);
}

/*
 * With Apptainer instances, we don't need to SIGCONT a paused process.
 * The instance keeps running until explicitly stopped. We stop it
 * when the last task exits (in task_exit), not here.
 * This function just tracks that all tasks have started.
 */
static int apptainer_stop_once(struct shared_memory *shm)
{
	atomic_fetch_add(&shm->started_tasks, 1);
	return (0);
}

int slurm_spank_apptainer_task_init_privileged(spank_t sp, int ac, char **av)
{
	int ret;

	if (!context.enabled)
		return (0);

	if (context.user_init_rv != 0)
		return (context.user_init_rv);

	ret = apptainer_start_once(&context.container, context.shm);
	if (ret < 0) {
		slurm_error("pyxis: couldn't start container");
		return (-1);
	}

	ret = container_get_namespaces(context.shm->ns_pid, &context.container);
	if (ret < 0) {
		slurm_error("pyxis: couldn't get container namespaces");
		return (-1);
	}
	/*
	 * Join mount and cgroup namespaces while still root (CAP_SYS_ADMIN).
	 * We skip setns(userns): Apptainer manages user namespace isolation
	 * at instance start, and joining the container's userns from outside
	 * causes the kernel to apply device-cgroup restrictions that block
	 * character-device opens (e.g. /dev/cxi* for CXI/Slingshot).
	 */
	if (context.container.cgroupns_fd >= 0) {
		ret = setns(context.container.cgroupns_fd, CLONE_NEWCGROUP);
		if (ret < 0)
			slurm_info("pyxis: couldn't join cgroup namespace: %s (non-fatal)", strerror(errno));
	}

	ret = setns(context.container.mntns_fd, CLONE_NEWNS);
	if (ret < 0) {
		slurm_error("pyxis: couldn't join mount namespace: %s", strerror(errno));
		return (-1);
	}

	return (0);
}

int slurm_spank_apptainer_task_init(spank_t sp, int ac, char **av)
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

	/*
	 * Namespace joins (mount, cgroup) were done in task_init_privileged
	 * while still root.  User namespace is intentionally skipped to
	 * preserve device access (see task_init_privileged comment).
	 */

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

	spank_ensure_path_has_bin(sp);

	if (pytorch_setup_needed(sp)) {
		ret = pytorch_setup(sp);
		if (ret < 0)
			goto fail;
	}


	/* Apptainer uses pivot_root like Enroot, no chdir(root)+chroot needed. */
	if (context.args->workdir != NULL) {
		ret = chdir(context.args->workdir);
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to %s: %s", context.args->workdir, strerror(errno));
			goto fail;
		}
	} else {
		ret = fchdir(context.container.cwd_fd);
		if (ret < 0) {
			slurm_error("pyxis: couldn't chdir to container cwd: %s", strerror(errno));
			goto fail;
		}
	}
	/*
	 * Seccomp credential-faking filter is not installed: it is only
	 * useful inside a user namespace (to fake setuid/setgid success
	 * for package managers).  Since this backend stays in the init
	 * user namespace for device access, the filter is unnecessary
	 * and cannot be installed without CAP_SYS_ADMIN.
	 */

	ret = apptainer_stop_once(context.shm);
	if (ret < 0)
		goto fail;

	rv = 0;

fail:
	return (rv);
}

static int apptainer_container_export(void)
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

	char instance_uri[PATH_MAX];
	ret = snprintf(instance_uri, sizeof(instance_uri), "instance://%s", context.container.name);
	if (ret < 0 || ret >= sizeof(instance_uri))
		return (-1);

	ret = apptainer_exec_wait_ctx((char *const[]){ "apptainer", "build", "--force", path, instance_uri, NULL });
	if (ret < 0) {
		apptainer_print_log_ctx(true);
		return (-1);
	}

	return (0);
}

static int apptainer_export(void)
{
	int ret;

	if (context.container.save_path == NULL)
		return (0);

	/* Check if job was interrupted before it fully started. */
	if (context.shm->started_tasks != context.job.local_task_count)
		return (0);

	ret = apptainer_container_export();
	if (ret < 0)
		return (-1);

	slurm_spank_log("pyxis: exported container %s to %s", context.container.name, context.container.save_path);

	return (0);
}

int slurm_spank_apptainer_task_exit(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = -1;

	if (!context.enabled)
		return (0);

	rv = 0;
	/* Last task to exit does the container export and/or container cleanup, if needed. */
	if (atomic_fetch_add(&context.shm->completed_tasks, 1) == context.job.local_task_count - 1) {
		ret = apptainer_export();
		if (ret < 0) {
			slurm_error("pyxis: failed to export container %s to %s", context.container.name, context.container.save_path);
			rv = -1;
		}

		/* Cleanup temporary SIF if the task running "apptainer pull" was interrupted. */
		if (context.container.temporary_image && context.container.image_path != NULL)
			unlink(context.container.image_path);

		if (context.container.temporary_rootfs) {
			slurm_info("pyxis: stopping apptainer instance: %s", context.container.name);

			ret = apptainer_container_stop();
			if (ret < 0)
				slurm_info("pyxis: failed to stop apptainer instance: %s", context.container.name);
		}

	}

	return (rv);
}

int pyxis_slurmstepd_apptainer_exit(spank_t sp, int ac, char **av)
{
	int ret;
	int rv = 0;

	free(context.container.name);
	free(context.container.image_path);
	free(context.container.save_path);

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
