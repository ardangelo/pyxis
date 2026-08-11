/*
 * Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2024, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 *
 * Multi-backend dispatcher and shared slurmstepd utility functions.
 *
 * Reads the backend= option from the plugstack configuration and
 * forwards slurmstepd lifecycle calls to the selected backend.
 * Also provides common functions used by all three backends.
 */

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <slurm/spank.h>

#include "common.h"
#include "config.h"
#include "backend.h"
#include "pyxis_slurmstepd.h"

static enum pyxis_backend active_backend = BACKEND_ENROOT;

int pyxis_slurmstepd_init(spank_t sp, int ac, char **av)
{
	struct plugin_config config;

	if (pyxis_config_parse(&config, ac, av) < 0)
		return (-1);

	active_backend = config.backend;

	switch (active_backend) {
	case BACKEND_ENROOT:
		return pyxis_slurmstepd_enroot_init(sp, ac, av);
	case BACKEND_APPTAINER:
		return pyxis_slurmstepd_apptainer_init(sp, ac, av);
	case BACKEND_PODMAN:
		return pyxis_slurmstepd_podman_init(sp, ac, av);
	}

	return (-1);
}

int pyxis_slurmstepd_post_opt(spank_t sp, int ac, char **av)
{
	switch (active_backend) {
	case BACKEND_ENROOT:
		return pyxis_slurmstepd_enroot_post_opt(sp, ac, av);
	case BACKEND_APPTAINER:
		return pyxis_slurmstepd_apptainer_post_opt(sp, ac, av);
	case BACKEND_PODMAN:
		return pyxis_slurmstepd_podman_post_opt(sp, ac, av);
	}

	return (-1);
}

int slurm_spank_user_init(spank_t sp, int ac, char **av)
{
	switch (active_backend) {
	case BACKEND_ENROOT:
		return slurm_spank_enroot_user_init(sp, ac, av);
	case BACKEND_APPTAINER:
		return slurm_spank_apptainer_user_init(sp, ac, av);
	case BACKEND_PODMAN:
		return slurm_spank_podman_user_init(sp, ac, av);
	}

	return (-1);
}

int slurm_spank_task_init_privileged(spank_t sp, int ac, char **av)
{
	switch (active_backend) {
	case BACKEND_APPTAINER:
		return slurm_spank_apptainer_task_init_privileged(sp, ac, av);
	default:
		/* Enroot and Podman do namespace joins in task_init */
		return (0);
	}
}

int slurm_spank_task_init(spank_t sp, int ac, char **av)
{
	switch (active_backend) {
	case BACKEND_ENROOT:
		return slurm_spank_enroot_task_init(sp, ac, av);
	case BACKEND_APPTAINER:
		return slurm_spank_apptainer_task_init(sp, ac, av);
	case BACKEND_PODMAN:
		return slurm_spank_podman_task_init(sp, ac, av);
	}

	return (-1);
}

int slurm_spank_task_exit(spank_t sp, int ac, char **av)
{
	switch (active_backend) {
	case BACKEND_ENROOT:
		return slurm_spank_enroot_task_exit(sp, ac, av);
	case BACKEND_APPTAINER:
		return slurm_spank_apptainer_task_exit(sp, ac, av);
	case BACKEND_PODMAN:
		return slurm_spank_podman_task_exit(sp, ac, av);
	}

	return (-1);
}

int pyxis_slurmstepd_exit(spank_t sp, int ac, char **av)
{
	switch (active_backend) {
	case BACKEND_ENROOT:
		return pyxis_slurmstepd_enroot_exit(sp, ac, av);
	case BACKEND_APPTAINER:
		return pyxis_slurmstepd_apptainer_exit(sp, ac, av);
	case BACKEND_PODMAN:
		return pyxis_slurmstepd_podman_exit(sp, ac, av);
	}

	return (-1);
}

/*
 * Shared utility functions used by all backends.
 */

int job_get_env(spank_t sp, struct job_info *job)
{
	spank_err_t rc;
	char **spank_environ = NULL;
	size_t environ_len = 0;
	int rv = -1;

	rc = spank_get_item(sp, S_JOB_ENV, &spank_environ);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job environment: %s", spank_strerror(rc));
		goto fail;
	}

	if (job->environ != NULL) {
		for (int i = 0; job->environ[i] != NULL; ++i)
			free(job->environ[i]);
		free(job->environ);
		job->environ = NULL;
	}

	/* We need to make a copy of the environment returned by the SPANK API. */
	for (size_t i = 0; spank_environ[i] != NULL; ++i)
		environ_len += 1;

	job->environ = malloc((environ_len + 1) * sizeof(char*));
	if (job->environ == NULL)
		goto fail;
	job->environ[environ_len] = NULL;

	for (size_t i = 0; i < environ_len; ++i) {
		job->environ[i] = strdup(spank_environ[i]);
		if (job->environ[i] == NULL)
			goto fail;
	}

	rv = 0;

fail:
	return (rv);
}

int read_proc_environ(pid_t pid, char **result, size_t *size)
{
	int ret;
	char path[PATH_MAX];
	int fd = -1;
	char *buf = NULL;
	size_t buf_size = 0;
	size_t len = 0;
	int rv = -1;

	ret = snprintf(path, sizeof(path), "/proc/%d/environ", pid);
	if (ret < 0 || (size_t)ret >= sizeof(path))
		goto fail;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		slurm_error("pyxis: couldn't open %s: %s", path, strerror(errno));
		goto fail;
	}

	buf_size = 4096;
	buf = malloc(buf_size + 1);
	if (buf == NULL)
		goto fail;

	for (;;) {
		ssize_t n;

		if (len >= buf_size) {
			buf_size *= 2;
			char *tmp = realloc(buf, buf_size + 1);
			if (tmp == NULL)
				goto fail;
			buf = tmp;
		}

		n = read(fd, buf + len, buf_size - len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			slurm_error("pyxis: couldn't read %s: %s", path, strerror(errno));
			goto fail;
		}
		if (n == 0)
			break;

		len += n;
	}

	/* From man 5 proc, there might not be a null byte at the end. */
	if (len > 0 && buf[len - 1] != '\0') {
		buf[len] = '\0';
		len += 1;
	}

	*result = buf;
	*size = len;
	buf = NULL;
	rv = 0;

fail:
	free(buf);
	xclose(fd);
	return (rv);
}

struct shared_memory *shm_init(void)
{
	struct shared_memory *shm = NULL;
	pthread_mutexattr_t mutex_attr;
	bool mutex_attr_valid = false;
	int ret;

	shm = mmap(0, sizeof(*shm), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shm == MAP_FAILED) {
		shm = NULL;
		goto fail;
	}

	ret = pthread_mutexattr_init(&mutex_attr);
	if (ret != 0)
		goto fail;
	mutex_attr_valid = true;

	ret = pthread_mutexattr_setpshared(&mutex_attr, PTHREAD_PROCESS_SHARED);
	if (ret != 0)
		goto fail;

	ret = pthread_mutexattr_setrobust(&mutex_attr, PTHREAD_MUTEX_ROBUST);
	if (ret != 0)
		goto fail;

	ret = pthread_mutex_init(&shm->mutex, &mutex_attr);
	if (ret != 0)
		goto fail;

	shm->init_tasks = 0;
	shm->started_tasks = 0;
	shm->completed_tasks = 0;
	shm->pid = -1;
	shm->ns_pid = -1;

	return shm;

fail:
	if (mutex_attr_valid)
		pthread_mutexattr_destroy(&mutex_attr);
	if (shm != NULL)
		munmap(shm, sizeof(*shm));
	return (NULL);
}

int shm_destroy(struct shared_memory *shm)
{
	int ret;

	if (shm == NULL)
		return (0);

	ret = pthread_mutex_lock(&shm->mutex);
	if (ret == EOWNERDEAD)
		pthread_mutex_consistent(&shm->mutex);
	if (ret == 0 || ret == EOWNERDEAD)
		pthread_mutex_unlock(&shm->mutex);

	ret = pthread_mutex_destroy(&shm->mutex);
	if (ret != 0)
		return (-1);

	ret = munmap(shm, sizeof(*shm));
	if (ret < 0)
		return (-1);

	return (0);
}

int spank_copy_env(spank_t sp, const char *from, const char *to, int overwrite)
{
	char buf[256];
	spank_err_t rc;

	rc = spank_getenv(sp, from, buf, sizeof(buf));
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: failed to get %s: %s", from, spank_strerror(rc));
		return (-1);
	}

	rc = spank_setenv(sp, to, buf, overwrite);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: failed to set %s: %s", to, spank_strerror(rc));
		return (-1);
	}

	return (0);
}

bool pytorch_setup_needed(spank_t sp)
{
	char buf[256];
	spank_err_t rc;

	rc = spank_getenv(sp, "PYTORCH_VERSION", buf, sizeof(buf));
	if (rc != ESPANK_SUCCESS)
		return (false);

	return (true);
}

static const struct {
	const char *from;
	const char *to;
} pytorch_remap_list[] = {
	{ "SLURM_PROCID", "RANK" },
	{ "SLURM_LOCALID", "LOCAL_RANK" },
	{ NULL, NULL }
};

/*
 * Here, we remap a few variables so that Pytorch multi-process and multi-node works well with
 * pyxis, even though PyTorch does not use MPI.
 */
int pytorch_setup(spank_t sp)
{
	int ret;

	for (int i = 0; pytorch_remap_list[i].from != NULL; ++i) {
		ret = spank_copy_env(sp, pytorch_remap_list[i].from, pytorch_remap_list[i].to, 1);
		if (ret < 0) {
			slurm_error("pyxis: pytorch: couldn't remap environment variable %s", pytorch_remap_list[i].from);
			return (-1);
		}
	}

	return (0);
}

int job_get_info(spank_t sp, struct job_info *job)
{
	spank_err_t rc;
	gid_t *spank_gids = NULL;
	int spank_ngids = 0;
	int rv = -1;

	rc = spank_get_item(sp, S_JOB_UID, &job->uid);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job uid: %s", spank_strerror(rc));
		goto fail;
	}

	rc = spank_get_item(sp, S_JOB_GID, &job->gid);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job gid: %s", spank_strerror(rc));
		goto fail;
	}

	rc = spank_get_item(sp, S_JOB_SUPPLEMENTARY_GIDS, &spank_gids, &spank_ngids);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job supplementary gids: %s", spank_strerror(rc));
		goto fail;
	}
	if (spank_ngids > 0 && spank_gids != NULL) {
		job->gids = malloc(spank_ngids * sizeof(*job->gids));
		if (job->gids == NULL) {
			slurm_error("pyxis: couldn't allocate supplementary gids");
			goto fail;
		}
		memcpy(job->gids, spank_gids, spank_ngids * sizeof(*job->gids));
		job->ngids = spank_ngids;
	}

	rc = spank_get_item(sp, S_JOB_ID, &job->jobid);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job ID: %s", spank_strerror(rc));
		goto fail;
	}

	rc = spank_get_item(sp, S_JOB_STEPID, &job->stepid);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job step ID: %s", spank_strerror(rc));
		goto fail;
	}

	rc = spank_get_item(sp, S_JOB_LOCAL_TASK_COUNT, &job->local_task_count);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job local task count: %s", spank_strerror(rc));
		goto fail;
	}

	rc = spank_get_item(sp, S_JOB_TOTAL_TASK_COUNT, &job->total_task_count);
	if (rc != ESPANK_SUCCESS) {
		slurm_error("pyxis: couldn't get job total task count: %s", spank_strerror(rc));
		goto fail;
	}

	/* This should probably be added to the API as a spank_item */
	rc = spank_getenv(sp, "PWD", job->cwd, sizeof(job->cwd));
	if (rc != ESPANK_SUCCESS)
		slurm_info("pyxis: couldn't get job cwd path: %s", spank_strerror(rc));

	job->privileged = (job->uid == 0);

	rv = 0;

fail:
	return (rv);
}

/* We do not want to inherit any environment variable from slurmstepd, except PATH */
int slurm_clear_env(void)
{
	int rv = -1;
	const char *p;
	char *saved_path = NULL;

	/* It's unclear if the pointer returned by getenv(3) will always persist after clearenv(3), so make a copy. */
	p = getenv("PATH");
	if (p != NULL) {
		saved_path = strdup(p);
		if (saved_path == NULL)
			goto fail;
	}

	if (clearenv() != 0)
		goto fail;

	if (saved_path != NULL) {
		if (setenv("PATH", saved_path, 1) < 0)
			goto fail;
	}

	rv = 0;

fail:
	free(saved_path);
	return (rv);
}

int spank_ensure_path_has_bin(spank_t sp)
{
	char path[4096];
	char *new_path = NULL;
	spank_err_t rc;

	rc = spank_getenv(sp, "PATH", path, sizeof(path));
	if (rc != ESPANK_SUCCESS)
		return (0);

	if (strstr(path, ":/bin") != NULL || strncmp(path, "/bin", 4) == 0)
		return (0);

	if (xasprintf(&new_path, "%s:/bin:/sbin", path) < 0)
		return (-1);

	rc = spank_setenv(sp, "PATH", new_path, 1);
	free(new_path);

	return (rc == ESPANK_SUCCESS ? 0 : -1);
}

#define TASK_ENV_MAX_LINES 64
#define TASK_ENV_MAX_LINE_LEN 4096

struct task_env_entry {
	char *storage;
	char *key;
	char *value;
};

static void free_task_env(struct task_env_entry *entries, size_t entries_len)
{
	for (size_t i = 0; i < entries_len; i++)
		free(entries[i].storage);
}

int run_task_env_script(spank_t sp, const char *script_path)
{
	static const char *pass_vars[] = {
		"SLURM_LOCALID", "SLURM_PROCID", "PMI_RANK", "PMI_SIZE",
		"SLURM_NODEID", "SLURM_STEP_NUM_TASKS", NULL
	};
	struct task_env_entry entries[TASK_ENV_MAX_LINES] = { 0 };
	char pass_bufs[6][256];
	const char *pass_vals[6] = { NULL };
	struct stat st;
	int pipefd[2] = { -1, -1 };
	pid_t pid;
	FILE *fp = NULL;
	char line[TASK_ENV_MAX_LINE_LEN + 2];
	size_t entries_len = 0;
	int status;
	bool rejected = false;

	if (script_path == NULL || script_path[0] == '\0')
		return (0);

	if (lstat(script_path, &st) != 0) {
		if (errno != ENOENT)
			slurm_error("pyxis: task env script: stat %s: %s", script_path, strerror(errno));
		return (errno == ENOENT ? 0 : -1);
	}

	if (!S_ISREG(st.st_mode)) {
		slurm_error("pyxis: task env script %s is not a regular file", script_path);
		return (-1);
	}

	if (st.st_uid != 0) {
		slurm_error("pyxis: task env script %s not owned by root (uid=%d)", script_path, st.st_uid);
		return (-1);
	}

	if (st.st_mode & (S_IWGRP | S_IWOTH)) {
		slurm_error("pyxis: task env script %s is group/world writable", script_path);
		return (-1);
	}

	for (size_t i = 0; pass_vars[i] != NULL; i++) {
		spank_err_t rc = spank_getenv(sp, pass_vars[i], pass_bufs[i], sizeof(pass_bufs[i]));
		if (rc == ESPANK_SUCCESS)
			pass_vals[i] = pass_bufs[i];
	}

	if (pipe(pipefd) < 0) {
		slurm_error("pyxis: task env script: pipe() failed: %s", strerror(errno));
		return (-1);
	}

	pid = fork();
	if (pid < 0) {
		slurm_error("pyxis: task env script: fork() failed: %s", strerror(errno));
		xclose(pipefd[0]);
		xclose(pipefd[1]);
		return (-1);
	}

	if (pid == 0) {
		xclose(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0)
			_exit(126);
		xclose(pipefd[1]);

		for (size_t i = 0; pass_vars[i] != NULL; i++) {
			if (pass_vals[i] != NULL)
				setenv(pass_vars[i], pass_vals[i], 1);
		}

		close_extra_fds();
		alarm(10);
		execl(script_path, script_path, (char *)NULL);
		_exit(127);
	}

	xclose(pipefd[1]);
	pipefd[1] = -1;

	fp = fdopen(pipefd[0], "r");
	if (fp == NULL) {
		slurm_error("pyxis: task env script: fdopen() failed: %s", strerror(errno));
		xclose(pipefd[0]);
		pipefd[0] = -1;
		rejected = true;
		goto wait_child;
	}
	pipefd[0] = -1;

	while (fgets(line, sizeof(line), fp) != NULL) {
		size_t len = strlen(line);
		bool has_newline = len > 0 && line[len - 1] == '\n';
		char *storage;
		char *eq;

		if (has_newline)
			line[--len] = '\0';

		if (len > TASK_ENV_MAX_LINE_LEN) {
			if (!rejected)
				slurm_error("pyxis: task env script line exceeds %d bytes", TASK_ENV_MAX_LINE_LEN);
			rejected = true;
			if (!has_newline) {
				int ch;
				while ((ch = fgetc(fp)) != '\n' && ch != EOF)
					;
			}
			continue;
		}

		if (line[0] == '\0' || line[0] == '#' || rejected)
			continue;

		eq = strchr(line, '=');
		if (eq == NULL || eq == line)
			continue;

		if (entries_len >= TASK_ENV_MAX_LINES) {
			slurm_error("pyxis: task env script produced too many lines (max %d)", TASK_ENV_MAX_LINES);
			rejected = true;
			continue;
		}

		storage = strdup(line);
		if (storage == NULL) {
			rejected = true;
			continue;
		}

		eq = strchr(storage, '=');
		*eq = '\0';
		entries[entries_len].storage = storage;
		entries[entries_len].key = storage;
		entries[entries_len].value = eq + 1;
		entries_len++;
	}

	if (ferror(fp)) {
		slurm_error("pyxis: couldn't read task env script output: %s", strerror(errno));
		rejected = true;
	}

wait_child:
	if (fp != NULL)
		fclose(fp);
	else if (pipefd[0] >= 0)
		xclose(pipefd[0]);

	status = child_wait_for_pid(pid);
	if (status < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		slurm_info("pyxis: task env script %s did not complete successfully (non-fatal)", script_path);
		rejected = true;
	}

	if (rejected) {
		free_task_env(entries, entries_len);
		return (0);
	}

	for (size_t i = 0; i < entries_len; i++) {
		spank_err_t rc = spank_setenv(sp, entries[i].key, entries[i].value, 1);
		if (rc != ESPANK_SUCCESS) {
			slurm_error("pyxis: task env script: failed to set %s: %s", entries[i].key, spank_strerror(rc));
			free_task_env(entries, entries_len);
			return (-1);
		}
		slurm_verbose("pyxis: task env: %s=%s", entries[i].key, entries[i].value);
	}

	free_task_env(entries, entries_len);
	return (0);
}

#define PROLOG_MAX_LINES 256
#define PROLOG_TIMEOUT_SEC 30

int container_run_task_prolog(spank_t sp, const char *script_path)
{
	struct stat st;
	int pipefd[2] = { -1, -1 };
	pid_t pid;
	FILE *fp = NULL;
	char *line = NULL;
	size_t line_len = 0;
	ssize_t nread;
	int status;
	int count = 0;
	int rv = -1;

	if (script_path == NULL || script_path[0] == '\0')
		return (0);

	if (script_path[0] != '/') {
		slurm_error("pyxis: --container-task-prolog path must be absolute: %s", script_path);
		return (-1);
	}

	if (stat(script_path, &st) != 0) {
		slurm_error("pyxis: --container-task-prolog: cannot stat %s: %s", script_path, strerror(errno));
		return (-1);
	}

	if (!S_ISREG(st.st_mode)) {
		slurm_error("pyxis: --container-task-prolog: %s is not a regular file", script_path);
		return (-1);
	}

	if (!(st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH))) {
		slurm_error("pyxis: --container-task-prolog: %s is not executable", script_path);
		return (-1);
	}

	if (pipe(pipefd) < 0) {
		slurm_error("pyxis: --container-task-prolog: pipe() failed: %s", strerror(errno));
		return (-1);
	}

	pid = fork();
	if (pid < 0) {
		xclose(pipefd[0]);
		xclose(pipefd[1]);
		slurm_error("pyxis: --container-task-prolog: fork() failed: %s", strerror(errno));
		return (-1);
	}

	if (pid == 0) {
		xclose(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0)
			_exit(126);
		xclose(pipefd[1]);
		alarm(PROLOG_TIMEOUT_SEC);
		execl(script_path, script_path, (char *)NULL);
		_exit(127);
	}

	xclose(pipefd[1]);
	pipefd[1] = -1;
	fp = fdopen(pipefd[0], "r");
	if (fp == NULL) {
		xclose(pipefd[0]);
		pipefd[0] = -1;
		goto wait_child;
	}
	pipefd[0] = -1;

	while ((nread = getline(&line, &line_len, fp)) != -1) {
		if (nread > 0 && line[nread - 1] == '\n')
			line[nread - 1] = '\0';

		if (line[0] == '\0' || line[0] == '#')
			continue;

		if (strncmp(line, "export ", 7) == 0) {
			char *payload = line + 7;
			char *eq = strchr(payload, '=');
			if (eq == NULL || eq == payload)
				continue;

			if (count >= PROLOG_MAX_LINES) {
				slurm_error("pyxis: container-task-prolog: too many output lines (max %d)", PROLOG_MAX_LINES);
				goto wait_child;
			}

			*eq = '\0';
			const char *key = payload;
			const char *val = eq + 1;
			spank_err_t rc = spank_setenv(sp, key, val, 1);
			if (rc != ESPANK_SUCCESS) {
				slurm_error("pyxis: container-task-prolog: failed to set %s: %s", key, spank_strerror(rc));
				goto wait_child;
			}
			slurm_verbose("pyxis: container-task-prolog: export %s=%s", key, val);
		} else if (strncmp(line, "unset ", 6) == 0) {
			const char *key = line + 6;
			if (*key == '\0')
				continue;

			if (count >= PROLOG_MAX_LINES) {
				slurm_error("pyxis: container-task-prolog: too many output lines (max %d)", PROLOG_MAX_LINES);
				goto wait_child;
			}

			spank_err_t rc = spank_unsetenv(sp, key);
			if (rc != ESPANK_SUCCESS) {
				slurm_error("pyxis: container-task-prolog: failed to unset %s: %s", key, spank_strerror(rc));
				goto wait_child;
			}
			slurm_verbose("pyxis: container-task-prolog: unset %s", key);
		} else if (strncmp(line, "print ", 6) == 0) {
			if (count >= PROLOG_MAX_LINES) {
				slurm_error("pyxis: container-task-prolog: too many output lines (max %d)", PROLOG_MAX_LINES);
				goto wait_child;
			}

			fprintf(stdout, "%s\n", line + 6);
			fflush(stdout);
		} else {
			continue;
		}

		count++;
	}

	rv = 0;

wait_child:
	free(line);
	if (fp != NULL)
		fclose(fp);
	else if (pipefd[0] >= 0)
		xclose(pipefd[0]);

	status = child_wait_for_pid(pid);
	if (status < 0) {
		slurm_error("pyxis: container-task-prolog %s could not be waited for: %s", script_path, strerror(errno));
		return (-1);
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		slurm_error("pyxis: container-task-prolog %s failed (exit status %d)",
			    script_path, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		rv = -1;
	}

	return (rv);
}

#define BACKEND_ARGS_MAX_LINES 64
#define BACKEND_ARG_MAX_LEN 4096

const char *default_backend_args_script(enum pyxis_backend backend)
{
	switch (backend) {
	case BACKEND_APPTAINER:
		return "/etc/pyxis/apptainer-args.sh";
	case BACKEND_PODMAN:
		return "/etc/pyxis/podman-args.sh";
	default:
		return NULL;
	}
}

static void free_backend_args(char **args, size_t args_len)
{
	for (size_t i = 0; i < args_len; i++)
		free(args[i]);
	free(args);
}

int run_backend_args_script(const char *script_path, char ***out_args, size_t *out_len)
{
	struct stat st;
	int pipefd[2] = { -1, -1 };
	pid_t pid;
	FILE *fp = NULL;
	char **args = NULL;
	size_t args_len = 0;
	size_t args_cap = 0;
	char line[BACKEND_ARG_MAX_LEN + 2];
	int status;
	bool rejected = false;

	*out_args = NULL;
	*out_len = 0;

	if (script_path == NULL || script_path[0] == '\0')
		return (-1);

	if (lstat(script_path, &st) != 0) {
		if (errno == ENOENT)
			slurm_verbose("pyxis: backend args script not found: %s", script_path);
		else
			slurm_error("pyxis: cannot stat backend args script %s: %s", script_path, strerror(errno));
		return (-1);
	}

	if (!S_ISREG(st.st_mode)) {
		slurm_error("pyxis: backend args script is not a regular file: %s", script_path);
		return (-1);
	}

	if (st.st_uid != 0) {
		slurm_error("pyxis: backend args script not owned by root: %s (uid=%d)", script_path, st.st_uid);
		return (-1);
	}

	if (st.st_mode & (S_IWGRP | S_IWOTH)) {
		slurm_error("pyxis: backend args script is group/world-writable: %s", script_path);
		return (-1);
	}

	if (pipe(pipefd) < 0) {
		slurm_error("pyxis: pipe() failed: %s", strerror(errno));
		return (-1);
	}

	pid = fork();
	if (pid < 0) {
		slurm_error("pyxis: fork() failed: %s", strerror(errno));
		xclose(pipefd[0]);
		xclose(pipefd[1]);
		return (-1);
	}

	if (pid == 0) {
		xclose(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0)
			_exit(127);
		xclose(pipefd[1]);

		close_extra_fds();

		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}

		alarm(10);
		execl("/bin/bash", "bash", script_path, (char *)NULL);
		_exit(127);
	}

	xclose(pipefd[1]);
	pipefd[1] = -1;

	fp = fdopen(pipefd[0], "r");
	if (fp == NULL) {
		slurm_error("pyxis: fdopen() failed: %s", strerror(errno));
		xclose(pipefd[0]);
		pipefd[0] = -1;
		rejected = true;
		goto wait_child;
	}
	pipefd[0] = -1;

	while (fgets(line, sizeof(line), fp) != NULL) {
		size_t len = strlen(line);
		bool has_newline = len > 0 && line[len - 1] == '\n';

		if (has_newline)
			line[--len] = '\0';

		if (len > BACKEND_ARG_MAX_LEN) {
			if (!rejected)
				slurm_error("pyxis: backend args script line exceeds %d bytes", BACKEND_ARG_MAX_LEN);
			rejected = true;
			if (!has_newline) {
				int ch;
				while ((ch = fgetc(fp)) != '\n' && ch != EOF)
					;
			}
			continue;
		}

		if (line[0] == '\0' || rejected)
			continue;

		if (args_len >= BACKEND_ARGS_MAX_LINES) {
			slurm_error("pyxis: backend args script produced too many lines (max %d)", BACKEND_ARGS_MAX_LINES);
			rejected = true;
			continue;
		}

		if (args_len >= args_cap) {
			size_t new_cap = args_cap ? args_cap * 2 : 16;
			char **tmp = realloc(args, new_cap * sizeof(char *));
			if (tmp == NULL) {
				rejected = true;
				continue;
			}
			args = tmp;
			args_cap = new_cap;
		}

		args[args_len] = strdup(line);
		if (args[args_len] == NULL) {
			rejected = true;
			continue;
		}
		args_len++;
	}

	if (ferror(fp)) {
		slurm_error("pyxis: couldn't read backend args script output: %s", strerror(errno));
		rejected = true;
	}

wait_child:
	if (fp != NULL)
		fclose(fp);
	else if (pipefd[0] >= 0)
		xclose(pipefd[0]);

	status = child_wait_for_pid(pid);
	if (status < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		slurm_info("pyxis: backend args script %s did not complete successfully (non-fatal)", script_path);
		rejected = true;
	}

	if (rejected) {
		free_backend_args(args, args_len);
		return (-1);
	}

	*out_args = args;
	*out_len = args_len;
	for (size_t i = 0; i < args_len; i++)
		slurm_verbose("pyxis: backend args script: %s", args[i]);

	return (0);
}
