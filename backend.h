/*
 * Copyright (c) 2019-2026, NVIDIA CORPORATION. All rights reserved.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 * SPDX-FileCopyrightText: Copyright Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: Apache-2.0
 *
 * Per-backend slurmstepd and slurmd function declarations.
 *
 * Each backend (enroot, apptainer, podman) provides its own implementation
 * of the slurmstepd init/post_opt/exit lifecycle, plus a container cleanup
 * function for the slurmd job epilog.
 */

#ifndef BACKEND_H_
#define BACKEND_H_

#include <sys/types.h>
#include <stdint.h>

#include <slurm/spank.h>

/* Enroot backend (slurmstepd_enroot.c, pyxis_slurmd.c) */
int pyxis_slurmstepd_enroot_init(spank_t sp, int ac, char **av);
int pyxis_slurmstepd_enroot_post_opt(spank_t sp, int ac, char **av);
int pyxis_slurmstepd_enroot_exit(spank_t sp, int ac, char **av);
int slurm_spank_enroot_user_init(spank_t sp, int ac, char **av);
int slurm_spank_enroot_task_init(spank_t sp, int ac, char **av);
int slurm_spank_enroot_task_exit(spank_t sp, int ac, char **av);
int enroot_container_cleanup(uid_t uid, gid_t gid, uint32_t jobid);

/* Apptainer backend (slurmstepd_apptainer.c, pyxis_slurmd.c) */
int pyxis_slurmstepd_apptainer_init(spank_t sp, int ac, char **av);
int pyxis_slurmstepd_apptainer_post_opt(spank_t sp, int ac, char **av);
int pyxis_slurmstepd_apptainer_exit(spank_t sp, int ac, char **av);
int slurm_spank_apptainer_user_init(spank_t sp, int ac, char **av);
int slurm_spank_apptainer_task_init_privileged(spank_t sp, int ac, char **av);
int slurm_spank_apptainer_task_init(spank_t sp, int ac, char **av);
int slurm_spank_apptainer_task_exit(spank_t sp, int ac, char **av);
int apptainer_container_cleanup(uid_t uid, gid_t gid, uint32_t jobid);

/* Podman backend (slurmstepd_podman.c, pyxis_slurmd.c) */
int pyxis_slurmstepd_podman_init(spank_t sp, int ac, char **av);
int pyxis_slurmstepd_podman_post_opt(spank_t sp, int ac, char **av);
int pyxis_slurmstepd_podman_exit(spank_t sp, int ac, char **av);
int slurm_spank_podman_user_init(spank_t sp, int ac, char **av);
int slurm_spank_podman_task_init(spank_t sp, int ac, char **av);
int slurm_spank_podman_task_exit(spank_t sp, int ac, char **av);
int podman_container_cleanup(uid_t uid, gid_t gid, uint32_t jobid);

#endif /* BACKEND_H_ */