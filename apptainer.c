/*
 * Copyright (c) 2020, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 *
 * Apptainer execution layer for Pyxis.
 */

#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <slurm/spank.h>

#include "apptainer.h"
#include "common.h"

pid_t apptainer_exec(uid_t uid, gid_t gid, int log_fd,
		     child_cb callback, char *const argv[])
{
	int ret;
	int null_fd = -1;
	int target_fd = -1;
	int oom_score_fd = -1;
	pid_t pid;
	char *argv_str;

	argv_str = join_strings(argv, " ");
	if (argv_str != NULL) {
		slurm_verbose("pyxis: running apptainer command: \"%s\"", argv_str);
		free(argv_str);
	}

	pid = fork();
	if (pid < 0) {
		slurm_error("pyxis: fork error: %s", strerror(errno));
		return (-1);
	}

	if (pid == 0) {
		/*
		 * Move log_fd out of the standard fd range (0-2) if needed.
		 * In some contexts (e.g. SPANK epilog), fd 0 is not open,
		 * so memfd_create can return fd 0. Without this, the dup2
		 * to STDIN_FILENO below would clobber log_fd.
		 */
		if (log_fd >= 0 && log_fd <= 2) {
			int new_fd = fcntl(log_fd, F_DUPFD_CLOEXEC, 3);
			if (new_fd < 0)
				_exit(EXIT_FAILURE);
			close(log_fd);
			log_fd = new_fd;
		}

		null_fd = open("/dev/null", O_RDWR);
		if (null_fd < 0)
			_exit(EXIT_FAILURE);

		ret = dup2(null_fd, STDIN_FILENO);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		/* Redirect stdout/stderr to the log file or /dev/null */
		if (log_fd >= 0)
			target_fd = log_fd;
		else
			target_fd = null_fd;

		ret = dup2(target_fd, STDOUT_FILENO);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		ret = dup2(target_fd, STDERR_FILENO);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		oom_score_fd = open("/proc/self/oom_score_adj", O_CLOEXEC | O_WRONLY | O_APPEND);
		if (oom_score_fd >= 0) {
			dprintf(oom_score_fd, "%d", 0);
			close(oom_score_fd);
		}

		if (close_extra_fds() < 0)
			_exit(EXIT_FAILURE);

		/*
		 * setgroups() is intentionally omitted here. Apptainer manages
		 * supplementary groups internally via its --fakeroot and
		 * user-namespace logic, so propagating the host supplementary
		 * GIDs would be incorrect.
		 */
		ret = setregid(gid, gid);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		ret = setreuid(uid, uid);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		if (callback != NULL) {
			ret = callback();
			if (ret < 0)
				_exit(EXIT_FAILURE);
		}

		execvpe("apptainer", argv, environ);

		_exit(EXIT_FAILURE);
	}

	return (pid);
}

static int child_wait(pid_t pid)
{
	int status;
	int ret;

	ret = waitpid(pid, &status, 0);
	if (ret < 0) {
		slurm_error("pyxis: could not wait for child %d: %s", pid, strerror(errno));
		return (-1);
	}

	if (WIFSIGNALED(status)) {
		slurm_error("pyxis: child %d terminated with signal %d", pid, WTERMSIG(status));
		return (-1);
	}

	if (WIFEXITED(status) && (status = WEXITSTATUS(status)) != 0) {
		slurm_error("pyxis: child %d failed with error code: %d", pid, status);
		return (-1);
	}

	return (0);
}

int apptainer_exec_wait(uid_t uid, gid_t gid, int log_fd,
			child_cb callback, char *const argv[])
{
	int ret;
	pid_t child;

	child = apptainer_exec(uid, gid, log_fd, callback, argv);
	if (child < 0)
		return (-1);

	ret = child_wait(child);
	if (ret < 0)
		return (-1);

	return (0);
}

void apptainer_print_log(int log_fd, bool error)
{
	int ret;
	FILE *fp;
	char *line;

	ret = lseek(log_fd, 0, SEEK_SET);
	if (ret < 0) {
		slurm_info("pyxis: couldn't rewind log file: %s", strerror(errno));
		return;
	}

	fp = fdopen(log_fd, "r");
	if (fp == NULL) {
		slurm_info("pyxis: couldn't open in-memory log for printing: %s", strerror(errno));
		return;
	}

	if (error)
		slurm_error("pyxis: printing apptainer log file:");
	while ((line = get_line_from_file(fp)) != NULL) {
		if (error)
			slurm_error("pyxis:     %s", line);
		else
			slurm_spank_log("%s", line);
		free(line);
	}

	return;
}

FILE *apptainer_exec_output(uid_t uid, gid_t gid,
			    child_cb callback, char *const argv[])
{
	int ret;
	int log_fd = -1;
	FILE *fp = NULL;

	log_fd = pyxis_memfd_create("apptainer-log", MFD_CLOEXEC);
	if (log_fd < 0) {
		slurm_error("pyxis: couldn't create in-memory log file: %s", strerror(errno));
		return (NULL);
	}

	ret = apptainer_exec_wait(uid, gid, log_fd, callback, argv);
	if (ret < 0) {
		slurm_error("pyxis: couldn't execute apptainer command");
		apptainer_print_log(log_fd, true);
		goto fail;
	}

	ret = lseek(log_fd, 0, SEEK_SET);
	if (ret < 0) {
		slurm_error("pyxis: couldn't rewind log file: %s", strerror(errno));
		goto fail;
	}

	fp = fdopen(log_fd, "r");
	if (fp == NULL) {
		slurm_error("pyxis: couldn't open in-memory log file: %s", strerror(errno));
		goto fail;
	}
	log_fd = -1;

fail:
	xclose(log_fd);

	return (fp);
}

/*
 * Parse instance entries from Apptainer JSON in a buffer.
 * Extracts (name, pid) pairs from `apptainer instance list -j` output.
 *
 * The JSON looks like:
 *   {"instances": [{"instance": "name", "pid": 12345, ...}, ...]}
 *
 * This is intentionally simple string scanning (not a full JSON parser)
 * but with bounds checks and hardened integer parsing.
 */
static int parse_instance_json(const char *buf, size_t len,
			       struct apptainer_instance **out, int *count)
{
	const char *pos = buf;
	const char *end = buf + len;
	struct apptainer_instance *instances = NULL;
	int n = 0;
	int capacity = 8;

	instances = calloc(capacity, sizeof(*instances));
	if (instances == NULL)
		return (-1);

	while (pos < end) {
		/* Find next "instance" key */
		const char *found = NULL;
		for (const char *p = pos; p + 12 < end; p++) {
			if (memcmp(p, "\"instance\"", 10) == 0) {
				found = p;
				break;
			}
		}
		if (found == NULL)
			break;

		/* Skip past "instance": and find the value string */
		pos = found + 10;
		while (pos < end && (*pos == ' ' || *pos == '\t' || *pos == ':'))
			pos++;
		if (pos >= end || *pos != '"')
			break;
		pos++; /* skip opening quote */

		const char *name_start = pos;
		const char *name_end = memchr(pos, '"', end - pos);
		if (name_end == NULL)
			break;

		size_t name_len = name_end - name_start;
		if (name_len >= APPTAINER_INSTANCE_NAME_MAX)
			name_len = APPTAINER_INSTANCE_NAME_MAX - 1;

		pos = name_end + 1;

		/* Find "pid" key near this instance entry */
		pid_t pid = 0;
		const char *pid_key = NULL;
		for (const char *p = pos; p + 10 <= end; p++) {
			if (memcmp(p, "\"pid\"", 5) == 0) {
				pid_key = p;
				break;
			}
			/* Stop at next instance entry */
			if (memcmp(p, "\"instance\"", 10) == 0)
				break;
		}
		if (pid_key != NULL) {
			const char *p = pid_key + 5;
			while (p < end && (*p == ' ' || *p == '\t' || *p == ':'))
				p++;
			if (p < end) {
				char *endptr;
				errno = 0;
				unsigned long n_val = strtoul(p, &endptr, 10);
				if (errno == 0 && endptr != p && n_val == (pid_t)n_val)
					pid = (pid_t)n_val;
			}
		}

		/* Store the instance */
		if (n >= capacity) {
			capacity *= 2;
			struct apptainer_instance *tmp = realloc(instances, capacity * sizeof(*instances));
			if (tmp == NULL) {
				free(instances);
				return (-1);
			}
			instances = tmp;
		}

		memcpy(instances[n].name, name_start, name_len);
		instances[n].name[name_len] = '\0';
		instances[n].pid = pid;
		n++;
	}

	*out = instances;
	*count = n;
	return (0);
}

int apptainer_parse_instances(FILE *fp, uid_t uid, gid_t gid,
			      struct apptainer_instance **out, int *count)
{
	int pipefd[2] = { -1, -1 };
	char *json_buf = NULL;
	size_t json_len = 0, json_cap = 4096;
	char *line = NULL;
	pid_t child;
	int status;
	int rv = -1;

	*out = NULL;
	*count = 0;

	/* Read all JSON output into a buffer, capped at APPTAINER_INSTANCE_LIST_MAX */
	json_buf = malloc(json_cap);
	if (json_buf == NULL)
		goto fail;

	while ((line = get_line_from_file(fp)) != NULL) {
		size_t line_len = strlen(line);

		if (json_len + line_len + 2 > APPTAINER_INSTANCE_LIST_MAX) {
			slurm_error("pyxis: apptainer instance list output too large (>%d bytes)",
				    APPTAINER_INSTANCE_LIST_MAX);
			free(line);
			goto fail;
		}

		if (json_len + line_len + 2 > json_cap) {
			while (json_cap < json_len + line_len + 2)
				json_cap *= 2;
			if (json_cap > APPTAINER_INSTANCE_LIST_MAX)
				json_cap = APPTAINER_INSTANCE_LIST_MAX;
			char *tmp = realloc(json_buf, json_cap);
			if (tmp == NULL) {
				free(line);
				goto fail;
			}
			json_buf = tmp;
		}
		memcpy(json_buf + json_len, line, line_len);
		json_len += line_len;
		json_buf[json_len++] = '\n';
		free(line);
		line = NULL;
	}
	if (json_len > 0)
		json_buf[json_len] = '\0';
	else {
		/* Empty output — no instances */
		*out = NULL;
		*count = 0;
		rv = 0;
		goto fail;
	}

	/*
	 * Fork a child to parse the JSON with dropped privileges.
	 * The child writes an array of apptainer_instance structs over a pipe.
	 */
	if (pipe(pipefd) < 0) {
		slurm_error("pyxis: pipe: %s", strerror(errno));
		goto fail;
	}

	child = fork();
	if (child < 0) {
		slurm_error("pyxis: fork: %s", strerror(errno));
		goto fail;
	}

	if (child == 0) {
		/* Child: drop privileges, parse, write results */
		close(pipefd[0]);

		if (setregid(gid, gid) < 0 || setreuid(uid, uid) < 0)
			_exit(EXIT_FAILURE);

		struct apptainer_instance *instances = NULL;
		int n = 0;

		if (parse_instance_json(json_buf, json_len, &instances, &n) < 0)
			_exit(EXIT_FAILURE);

		/* Write count, then array */
		if (write(pipefd[1], &n, sizeof(n)) != sizeof(n))
			_exit(EXIT_FAILURE);
		if (n > 0) {
			size_t sz = n * sizeof(struct apptainer_instance);
			if (write(pipefd[1], instances, sz) != (ssize_t)sz)
				_exit(EXIT_FAILURE);
		}

		free(instances);
		close(pipefd[1]);
		_exit(EXIT_SUCCESS);
	}

	/* Parent: read results from child */
	close(pipefd[1]);
	pipefd[1] = -1;

	int n = 0;
	ssize_t r = read(pipefd[0], &n, sizeof(n));
	if (r != sizeof(n) || n < 0) {
		/* Child failed or wrote bad data */
		waitpid(child, &status, 0);
		goto fail;
	}

	if (n > 0) {
		struct apptainer_instance *instances = calloc(n, sizeof(*instances));
		if (instances == NULL) {
			waitpid(child, &status, 0);
			goto fail;
		}

		size_t sz = n * sizeof(struct apptainer_instance);
		size_t total = 0;
		while (total < sz) {
			r = read(pipefd[0], (char *)instances + total, sz - total);
			if (r <= 0) {
				free(instances);
				waitpid(child, &status, 0);
				goto fail;
			}
			total += r;
		}

		*out = instances;
		*count = n;
	}

	waitpid(child, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		free(*out);
		*out = NULL;
		*count = 0;
		goto fail;
	}

	rv = 0;

fail:
	free(json_buf);
	free(line);
	if (pipefd[0] >= 0) close(pipefd[0]);
	if (pipefd[1] >= 0) close(pipefd[1]);
	return (rv);
}
