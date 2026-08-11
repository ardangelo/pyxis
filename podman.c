/*
 * Copyright (c) 2024, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 *
 * Podman execution layer for Pyxis.
 */

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include <slurm/spank.h>

#include "podman.h"
#include "common.h"

pid_t podman_exec(uid_t uid, gid_t gid, int ngids, const gid_t *gids,
		  int log_fd, int (*callback)(void), char *const argv[])
{
	pid_t pid;

	char *argv_str = join_strings(argv, " ");
	if (argv_str != NULL) {
		slurm_verbose("pyxis: running podman command: \"%s\"", argv_str);
		free(argv_str);
	}

	pid = fork();
	if (pid < 0) {
		slurm_error("pyxis: fork error: %s", strerror(errno));
		return (-1);
	}

	if (pid == 0) {
		int ret;
		int null_fd = -1;
		int target_fd = -1;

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

		null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (null_fd < 0)
			_exit(EXIT_FAILURE);

		ret = dup2(null_fd, STDIN_FILENO);
		if (ret < 0)
			_exit(EXIT_FAILURE);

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

		if (callback != NULL) {
			ret = callback();
			if (ret < 0)
				_exit(EXIT_FAILURE);
		}

		/*
		 * Attempt to set oom_score_adj to 0, as it's often set to -1000 (OOM killing
		 * disabled), inherited from slurmstepd or slurmd.
		 */
		int oom_score_fd = open("/proc/self/oom_score_adj", O_CLOEXEC | O_WRONLY | O_APPEND);
		if (oom_score_fd >= 0) {
			dprintf(oom_score_fd, "%d", 0);
			close(oom_score_fd);
		}

		/*
		 * Do NOT call close_extra_fds() here.  Rootless podman requires
		 * fd inheritance between the forked child and conmon for the sync
		 * pipe.  The plugin's own fds (log_fd, namespace fds) are all
		 * O_CLOEXEC and won't leak across execvpe.
		 */

		if (ngids > 0 && gids != NULL) {
			if (setgroups(ngids, gids) < 0)
				slurm_info("pyxis: setgroups: %s (non-fatal)", strerror(errno));
		}
		ret = setregid(gid, gid);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		ret = setreuid(uid, uid);
		if (ret < 0)
			_exit(EXIT_FAILURE);

		sigset_t mask;
		sigemptyset(&mask);
		sigprocmask(SIG_SETMASK, &mask, NULL);

		for (int i = SIGRTMIN; i <= SIGRTMAX; ++i)
			signal(i, SIG_DFL);

		execvpe("podman", argv, environ);
		slurm_error("pyxis: podman: %s", strerror(errno));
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
		slurm_error("pyxis: waitpid error: %s", strerror(errno));
		return (-1);
	}

	if (WIFSIGNALED(status)) {
		slurm_error("pyxis: podman killed by signal %d", WTERMSIG(status));
		return (-1);
	}

	if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
		slurm_error("pyxis: podman exited with status %d", WEXITSTATUS(status));
		return (-1);
	}

	return (0);
}

int podman_exec_wait(uid_t uid, gid_t gid, int ngids, const gid_t *gids,
		     int log_fd, int (*callback)(void), char *const argv[])
{
	pid_t child;

	child = podman_exec(uid, gid, ngids, gids, log_fd, callback, argv);
	if (child < 0)
		return (-1);

	return child_wait(child);
}

void podman_print_log(int log_fd, bool error)
{
	FILE *fp;
	char *line = NULL;
	size_t len = 0;

	if (log_fd < 0)
		return;

	if (lseek(log_fd, 0, SEEK_SET) < 0)
		return;

	fp = fdopen(dup(log_fd), "r");
	if (fp == NULL)
		return;

	if (error)
		slurm_error("pyxis: printing podman log file:");

	while (getline(&line, &len, fp) != -1) {
		/* Remove trailing newline */
		size_t line_len = strlen(line);
		if (line_len > 0 && line[line_len - 1] == '\n')
			line[line_len - 1] = '\0';

		if (error)
			slurm_error("pyxis:     %s", line);
		else
			slurm_info("pyxis:     %s", line);
	}

	free(line);
	fclose(fp);
}

FILE *podman_exec_output(uid_t uid, gid_t gid, int ngids, const gid_t *gids,
			 int (*callback)(void), char *const argv[])
{
	int ret;
	int log_fd = -1;
	FILE *fp;

	log_fd = pyxis_memfd_create("podman-log", MFD_CLOEXEC);
	if (log_fd < 0)
		return (NULL);

	ret = podman_exec_wait(uid, gid, ngids, gids, log_fd, callback, argv);
	if (ret < 0) {
		slurm_error("pyxis: couldn't execute podman command");
		podman_print_log(log_fd, true);
		close(log_fd);
		return (NULL);
	}

	if (lseek(log_fd, 0, SEEK_SET) < 0) {
		close(log_fd);
		return (NULL);
	}

	fp = fdopen(log_fd, "r");
	if (fp == NULL) {
		close(log_fd);
		return (NULL);
	}

	return (fp);
}
