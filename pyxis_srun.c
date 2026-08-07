/*
 * Copyright (c) 2020, NVIDIA CORPORATION. All rights reserved.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pyxis_srun.h"
#include "args.h"

struct plugin_context {
	struct plugin_args *args;
};

static struct plugin_context context = {
	.args = NULL,
};

static int mount_user_flags(const struct mount_entry *mount, const char **user_flags)
{
	static const char *const prefixes[] = {
		"x-create=auto,rbind",
		"x-create=dir",
		"x-detach",
	};

	if (mount->flags == NULL) {
		*user_flags = "";
		return (0);
	}

	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
		size_t prefix_len = strlen(prefixes[i]);

		if (strncmp(mount->flags, prefixes[i], prefix_len) != 0)
			continue;
		if (mount->flags[prefix_len] == '\0') {
			*user_flags = "";
			return (0);
		}
		if (mount->flags[prefix_len] == ',') {
			*user_flags = mount->flags + prefix_len + 1;
			return (0);
		}
	}

	slurm_error("pyxis: cannot serialize mount with unexpected internal flags: %s",
		    mount->flags);
	return (-1);
}

static int serialize_mounts(char *buf, size_t size)
{
	size_t used = 0;

	for (size_t i = 0; i < context.args->mounts_len; ++i) {
		const struct mount_entry *mount = &context.args->mounts[i];
		const char *user_flags;
		int len;

		if (mount_user_flags(mount, &user_flags) < 0)
			return (-1);

		len = snprintf(buf + used, size - used, "%s%s:%s%s",
			       i == 0 ? "" : ",", mount->source, mount->target,
			       *user_flags == '\0' ? "" : ":");
		if (len < 0 || (size_t)len >= size - used)
			goto too_long;
		used += (size_t)len;

		for (size_t j = 0; user_flags[j] != '\0'; ++j) {
			if (used + 1 >= size)
				goto too_long;
			buf[used++] = user_flags[j] == ',' ? '+' : user_flags[j];
		}
		buf[used] = '\0';
	}

	return (0);

too_long:
	slurm_error("pyxis: serialized container mounts exceed the %d-byte carrier limit",
		    SPANK_PYXIS_MOUNTS_MAX - 1);
	return (-1);
}

int pyxis_srun_init(spank_t sp, int ac, char **av)
{
	context.args = pyxis_args_register(sp);
	if (context.args == NULL) {
		slurm_error("pyxis: failed to register arguments");
		return (-1);
	}

	return (0);
}

int pyxis_srun_post_opt(spank_t sp, int ac, char **av)
{
	/* Check environment variables for default values after command-line processing */
	pyxis_args_check_environment_variables(sp);

	if (context.args != NULL && context.args->mounts_len > 1) {
		char serialized[SPANK_PYXIS_MOUNTS_MAX];

		if (serialize_mounts(serialized, sizeof(serialized)) < 0) {
			unsetenv("SPANK_PYXIS_MOUNTS");
			return (-1);
		}
		if (setenv("SPANK_PYXIS_MOUNTS", serialized, 1) < 0) {
			slurm_error("pyxis: could not set SPANK_PYXIS_MOUNTS: %s", strerror(errno));
			unsetenv("SPANK_PYXIS_MOUNTS");
			return (-1);
		}
	} else if (unsetenv("SPANK_PYXIS_MOUNTS") < 0) {
		slurm_error("pyxis: could not clear SPANK_PYXIS_MOUNTS: %s", strerror(errno));
		return (-1);
	}

	/* Calling pyxis_args_enabled() for arguments validation */
	pyxis_args_enabled();

	return (0);
}

int pyxis_srun_exit(spank_t sp, int ac, char **av)
{
	pyxis_args_free();

	memset(&context, 0, sizeof(context));

	return (0);
}


