/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "tritonSharedBridge.h"

/* The global D3DKMT share handle through which an opener imports the memory
 * of a shared texture (vgpu_triton_backend.c).
 *
 * A shared texture's description carries its exporter's share handle, but
 * that one dies with the exporter's texture, at any moment: the creator may
 * release its texture while another device is opening it, and an NT handle
 * keeps the texture alive long after its creator let go.  What an opener can
 * rely on is the host resource, which the KMD keeps for as long as the shared
 * texture has an allocation (VioGpuAdapter::HostResourceAdopt).  So every
 * opener imports through a share of its own process: an allocation of this
 * process that adopts the host resource. */
struct vgpu_opener_share {
   HANDLE handle;     /* valid until vgpu_opener_share_drop */
   uint32_t adoption; /* our D3DKMT resource behind the handle */
   struct vgpu_held_share *held; /* the process keeps it for the next open, or NULL */
};

bool vgpu_opener_share_of(const struct triton_shared_texture_desc *desc, struct vgpu_opener_share *share);

/* The importer holds its own reference by now. */
void vgpu_opener_share_drop(struct vgpu_opener_share *share);
