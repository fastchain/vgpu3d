/*
 * vgpu D3D12 backend glue: the pieces of Triton's D3D12 DDI layer that the
 * upstream Neptune build gets from its wire protocol (host rings, the host's
 * root-signature serializer), answered in-process for the vkd3d-proton device
 * (see npt_d3d12_create_device_internal in vgpu_triton_backend.c).
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdlib.h>

#include "triton12.h"
#include "triton_log.h"
#include "tritonSharedBridge.h"
#include "vgpu_blt.h"
#include "vgpu_share.h"
#include "vgpu_wc_copy.h"

struct npt_ring;

/* No wire rings in-process: vkd3d-proton orders its own queues, so the
 * tile-mapping edges Triton keeps across rings have nothing to name. */
struct npt_ring *
npt_com_object_ring_seqno(void *self, UINT32 *out_seqno)
{
   (void)self;
   if (out_seqno)
      *out_seqno = 0;
   return NULL;
}

void
npt_ring_order_after_ring(struct npt_ring *ring, const struct npt_ring *target, UINT32 seqno)
{
   (void)ring;
   (void)target;
   (void)seqno;
}

/* Kernel gate tokens are retired by the Neptune host; the in-process queue
 * gate waits on the drain fence instead (triton12QueueGate). */
BOOL
npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT64 value, UINT64 *kmd_token_out)
{
   (void)fence_wrapper;
   (void)value;
   if (kmd_token_out)
      *kmd_token_out = 0;
   return FALSE;
}

/* vkd3d-proton creates row-major (linear) textures only as buffers. */
BOOL
npt_d3d12_host_takes_row_major_texture(void *device_wrapper)
{
   (void)device_wrapper;
   return FALSE;
}

typedef HRESULT(WINAPI *PFN_SERIALIZE_VERSIONED_VGPU)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **,
                                                      ID3DBlob **);

/* The runtime's own serializer: this UMD always runs inside a process that
 * loaded d3d12.dll. */
HRESULT __stdcall
npt_D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pRootSignature,
                                         ID3DBlob **ppBlob, ID3DBlob **ppErrorBlob)
{
   static PFN_SERIALIZE_VERSIONED_VGPU pfn;
   if (!pfn) {
      HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
      if (!d3d12)
         d3d12 = LoadLibraryW(L"d3d12.dll");
      if (d3d12)
         pfn = (PFN_SERIALIZE_VERSIONED_VGPU)(void *)GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature");
   }
   if (!pfn) {
      TR_LOG("vgpu: D3D12SerializeVersionedRootSignature unavailable");
      return E_NOTIMPL;
   }
   return pfn(pRootSignature, ppBlob, ppErrorBlob);
}

/* ---- opening shared textures ------------------------------------------------
 *
 * ID3D12Device::OpenSharedHandle reaches the driver as pfnOpenHeapAndResource
 * with the exporter's shared-texture description (tritonResource12.c).  The
 * exporter is a DXVK texture (D3D11) or a vkd3d-proton resource (D3D12); either
 * way desc->modifier is the global KMT handle of its Venus memory (see
 * tritonSharedBridgeExportBlob), which our vkd3d-proton build imports. */
typedef HRESULT(WINAPI *PFN_VKD3D_OPEN_SHARED_TEXTURE_VGPU)(ID3D12Device *, const D3D12_RESOURCE_DESC *,
                                                            D3D12_RESOURCE_STATES, HANDLE, ID3D12Resource **);

void *
tritonSharedBridgeOpenRes12(void *pDeviceWrapper, uint32_t res_id, const struct triton_shared_texture_desc *desc,
                            uint32_t initial_state)
{
   ID3D12Device *dev = pDeviceWrapper;
   if (desc->create_ctx_id != VIOGPU_SHARED_IMPORT_CTX || !desc->modifier) {
      TR_LOG("vgpu: open12 res_id=%u: not a vgpu export (ctx=0x%x)", res_id, desc->create_ctx_id);
      return NULL;
   }

   /* the vkd3d-proton module is the one that implements the device */
   HMODULE core = NULL;
   PFN_VKD3D_OPEN_SHARED_TEXTURE_VGPU open_shared = NULL;
   if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCWSTR)(void *)dev->lpVtbl, &core) && core)
      open_shared = (PFN_VKD3D_OPEN_SHARED_TEXTURE_VGPU)(void *)GetProcAddress(core, "vkd3d_vgpu_open_shared_texture");
   if (!open_shared) {
      TR_LOG("vgpu: open12: this vkd3d-proton build cannot open shared textures");
      return NULL;
   }

   D3D12_RESOURCE_DESC d;
   memset(&d, 0, sizeof(d));
   d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   d.Width = desc->width;
   d.Height = desc->height;
   d.DepthOrArraySize = (UINT16)(desc->array_size ? desc->array_size : 1);
   d.MipLevels = (UINT16)(desc->mip_levels ? desc->mip_levels : 1);
   d.Format = (DXGI_FORMAT)desc->format;
   d.SampleDesc.Count = desc->sample_count ? desc->sample_count : 1;
   d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   /* the flags vkd3d-proton derives from a D3D11 texture's bind flags */
   if (desc->bind_flags & D3D11_BIND_RENDER_TARGET)
      d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   if (desc->bind_flags & D3D11_BIND_DEPTH_STENCIL) {
      d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
      if (!(desc->bind_flags & D3D11_BIND_SHADER_RESOURCE))
         d.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
   } else {
      d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
   }
   if (desc->bind_flags & D3D11_BIND_UNORDERED_ACCESS)
      d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

   struct vgpu_opener_share share;
   if (!vgpu_opener_share_of(desc, &share)) {
      TR_LOG("vgpu: open12 res_id=%u: no share of the host resource", res_id);
      return NULL;
   }

   ID3D12Resource *tex = NULL;
   HRESULT hr = open_shared(dev, &d, (D3D12_RESOURCE_STATES)initial_state, share.handle, &tex);
   vgpu_opener_share_drop(&share);
   if (FAILED(hr) || !tex) {
      TR_LOG("vgpu: open12 res_id=%u share=0x%llx %ux%u fmt=%u state=0x%x failed 0x%08lx", res_id,
             (unsigned long long)desc->modifier, desc->width, desc->height, desc->format, initial_state,
             (unsigned long)hr);
      return NULL;
   }
   return tex;
}

/* ---- blt presents of BGRX sources (D3D9On12) ------------------------------
 *
 * A blt present reaches DWM through the KMD, whose virgl copy cannot read the
 * shared companion of a BGRX source: the host refuses it as the copy source,
 * and the window shows nothing.  Present from a ring of coherent virgl 3D
 * allocations instead, as the D3D11 path does (vgpuBltSource):
 *
 *   t12Present        records a copy of the source into the next slot's
 *                     readback buffer at the end of the open list, which the
 *                     runtime executes before submitting the kernel present;
 *   ExecuteCommandLists  waits for the batch (the CPU-waited queue gate), then
 *                     copies each recorded slot's pixels into its coherent
 *                     allocation (vgpuBlt12Finish).
 *
 * The ring is created at the source's first such present and reused; slots
 * cycle so a kernel present still waiting for DWM's next frame keeps its
 * pixels.  Lists hold a reference while a present is pending, so a source
 * destroyed between record and execute keeps its allocations until then. */

struct vgpu_blt12 {
   LONG refs;
   PTRITON12_DEVICE dev;
   UINT width, height;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
   UINT next;
   D3DKMT_HANDLE coherent[VGPU_BLT_SOURCE_RING];
   ID3D12Resource *readback[VGPU_BLT_SOURCE_RING];
};

static void
vgpu_blt12_unref(struct vgpu_blt12 *b)
{
   if (!b || InterlockedDecrement(&b->refs))
      return;
   for (UINT i = 0; i < VGPU_BLT_SOURCE_RING; i++) {
      if (b->readback[i])
         ID3D12Resource_Release(b->readback[i]);
      triton12DeallocateKM(b->dev, NULL, &b->coherent[i]);
   }
   HeapFree(GetProcessHeap(), 0, b);
}

/* On unless VGPU_BLT12=0 or HKLM\SOFTWARE\vgpu Blt12 (REG_DWORD) = 0; off, BGRX
 * sources take the companion path as before. */
static BOOL
vgpu_blt12_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0) {
      char e[8];
      DWORD v = 1, n = sizeof(v);
      if (GetEnvironmentVariableA("VGPU_BLT12", e, sizeof(e)))
         v = atoi(e);
      else if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\vgpu", "Blt12", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
                            NULL, &v, &n) != ERROR_SUCCESS)
         v = 1;
      enabled = v != 0;
      TR_LOG("12.Blt: BGRX blt presents through coherent allocations %s", enabled ? "on" : "off");
   }
   return enabled;
}

BOOL
vgpuBlt12Wanted(const PTRITON12_RESOURCE src)
{
   return vgpu_blt12_enabled() && src->Desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM && src->Desc.SampleDesc.Count == 1 &&
          src->Desc.ResourceType == D3D12DDI_RT_TEXTURE2D && src->Desc.DepthOrArraySize == 1 &&
          src->Desc.MipLevels <= 1 && src->Desc.Width && src->Desc.Width <= UINT_MAX / 4 &&
          src->Desc.Height;
}

/* One coherent allocation, resident and GPU-VA mapped: under GpuMmu the host
 * resource gets its guest backing only once it has a GPU VA. */
static D3DKMT_HANDLE
vgpu_blt12_coherent_alloc(PTRITON12_DEVICE dev, UINT width, UINT height)
{
   VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX exchange = {0};
   vgpuInitBltAllocation(&exchange.Base, width, height);
   exchange.LookupCookie = vgpuMintAllocCookie();
   D3D12DDI_ALLOCATION_INFO_0022 info = {0};
   info.pPrivateDriverData = &exchange;
   info.PrivateDriverDataSize = sizeof(exchange);
   D3D12DDICB_ALLOCATE_0022 alloc = {0};
   alloc.NumAllocations = 1;
   alloc.pAllocationInfo = &info;
   HRESULT hr = dev->pUMCallbacks->pfnAllocateCb(dev->hRTDevice, &alloc);
   if (FAILED(hr) || !info.hAllocation) {
      TR_LOG("12.Blt: coherent alloc %ux%u failed 0x%08lx", width, height, (unsigned long)hr);
      return 0;
   }
   D3DKMT_HANDLE h = info.hAllocation;
   hr = tritonKmRequestResidency(&dev->Km, h);
   if (SUCCEEDED(hr)) {
      D3DDDI_MAPGPUVIRTUALADDRESS map = {0};
      map.hPagingQueue = dev->Km.hPagingQueue;
      map.hAllocation = h;
      map.SizeInPages = (exchange.Base.Size + 4095) / 4096;
      map.Protection.Write = 1;
      hr = dev->KTCallbacks.pfnMapGpuVirtualAddressCb(dev->Km.hRTDevice, &map);
      hr = tritonKmWaitPaging(&dev->Km, hr, map.PagingFenceValue);
      if (SUCCEEDED(hr) && !map.VirtualAddress)
         hr = E_FAIL;
   }
   if (FAILED(hr)) {
      TR_LOG("12.Blt: coherent alloc 0x%x %ux%u: residency/GPU VA failed 0x%08lx", h, width, height,
             (unsigned long)hr);
      triton12DeallocateKM(dev, NULL, &h);
      return 0;
   }
   return h;
}

static struct vgpu_blt12 *
vgpu_blt12_create(PTRITON12_DEVICE dev, PTRITON12_RESOURCE src)
{
   struct vgpu_blt12 *b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*b));
   if (!b)
      return NULL;
   b->refs = 1;
   b->dev = dev;
   b->width = (UINT)src->Desc.Width;
   b->height = src->Desc.Height;

   D3D12_RESOURCE_DESC tex;
   src->pResource->lpVtbl->GetDesc(src->pResource, &tex); /* MinGW's macro returns the struct */
   UINT rows;
   UINT64 rowSize, size;
   ID3D12Device_GetCopyableFootprints(dev->pDev, &tex, 0, 1, 0, &b->footprint, &rows, &rowSize, &size);
   if (rows != b->height || rowSize != (UINT64)b->width * 4 || size == UINT64_MAX || size > SIZE_MAX) {
      TR_LOG("12.Blt: unexpected footprint %ux%u rows=%u row=%llu", b->width, b->height, rows,
             (unsigned long long)rowSize);
      vgpu_blt12_unref(b);
      return NULL;
   }

   D3D12_HEAP_PROPERTIES heap = {0};
   heap.Type = D3D12_HEAP_TYPE_READBACK;
   heap.CreationNodeMask = heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC buf = {0};
   buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   buf.Width = size;
   buf.Height = buf.DepthOrArraySize = buf.MipLevels = buf.SampleDesc.Count = 1;
   buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   for (UINT i = 0; i < VGPU_BLT_SOURCE_RING; i++) {
      HRESULT hr = ID3D12Device_CreateCommittedResource(dev->pDev, &heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                        &IID_ID3D12Resource, (void **)&b->readback[i]);
      b->coherent[i] = SUCCEEDED(hr) ? vgpu_blt12_coherent_alloc(dev, b->width, b->height) : 0;
      if (!b->coherent[i]) {
         vgpu_blt12_unref(b);
         return NULL;
      }
   }
   TR_LOG("12.Blt: %ux%u source %p presents through %u coherent allocations", b->width, b->height,
          (void *)src, VGPU_BLT_SOURCE_RING);
   return b;
}

HRESULT
vgpuBlt12Record(PTRITON12_LIST l, PTRITON12_RESOURCE src, D3DKMT_HANDLE *phAllocation)
{
   PTRITON12_DEVICE dev = l->pDev;
   if (!dev->pUMCallbacks->pfnAllocateCb || !dev->KTCallbacks.pfnMapGpuVirtualAddressCb ||
       !dev->KTCallbacks.pfnLock2Cb || !dev->KTCallbacks.pfnUnlock2Cb)
      return E_NOTIMPL;
   if (l->VgpuBltCount == VGPU_BLT12_PENDING)
      return E_OUTOFMEMORY;
   if (!src->VgpuBlt) {
      src->VgpuBlt = vgpu_blt12_create(dev, src);
      if (!src->VgpuBlt)
         return E_FAIL;
   }
   struct vgpu_blt12 *b = src->VgpuBlt;
   const UINT slot = b->next;
   b->next = (b->next + 1) % VGPU_BLT_SOURCE_RING;

   D3D12_TEXTURE_COPY_LOCATION from = {0}, to = {0};
   from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   from.pResource = src->pResource;
   to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   to.PlacedFootprint = b->footprint;
   to.pResource = b->readback[slot];
   ID3D12GraphicsCommandList_CopyTextureRegion(l->pList, &to, 0, 0, 0, &from, NULL);

   InterlockedIncrement(&b->refs);
   l->VgpuBlt[l->VgpuBltCount] = b;
   l->VgpuBltSlot[l->VgpuBltCount] = slot;
   l->VgpuBltCount++;
   *phAllocation = b->coherent[slot];
   return S_OK;
}

static HRESULT
vgpu_blt12_fill(struct vgpu_blt12 *b, UINT slot)
{
   PTRITON12_DEVICE dev = b->dev;
   const D3D12_SUBRESOURCE_FOOTPRINT *fp = &b->footprint.Footprint;
   const UINT rowBytes = b->width * 4;
   D3D12_RANGE read = {(SIZE_T)b->footprint.Offset,
                       (SIZE_T)b->footprint.Offset + (SIZE_T)(b->height - 1) * fp->RowPitch + rowBytes};
   BYTE *mapped = NULL;
   HRESULT hr = ID3D12Resource_Map(b->readback[slot], 0, &read, (void **)&mapped);
   if (FAILED(hr))
      return hr;
   D3DDDICB_LOCK2 lock = {0};
   lock.hAllocation = b->coherent[slot];
   hr = dev->KTCallbacks.pfnLock2Cb(dev->Km.hRTDevice, &lock);
   if (SUCCEEDED(hr)) {
      if (lock.pData && mapped) {
         const BYTE *s = mapped + b->footprint.Offset;
         for (UINT y = 0; y < b->height; y++)
            vgpu_copy_from_gpu((BYTE *)lock.pData + (SIZE_T)y * rowBytes, s + (SIZE_T)y * fp->RowPitch, rowBytes);
      } else {
         hr = E_FAIL;
      }
      D3DDDICB_UNLOCK2 unlock = {0};
      unlock.hAllocation = b->coherent[slot];
      const HRESULT unlockHr = dev->KTCallbacks.pfnUnlock2Cb(dev->Km.hRTDevice, &unlock);
      if (SUCCEEDED(hr))
         hr = unlockHr;
   }
   D3D12_RANGE written = {0};
   ID3D12Resource_Unmap(b->readback[slot], 0, &written);
   return hr;
}

void
vgpuBlt12Finish(PTRITON12_LIST l, BOOL gpuDone)
{
   for (UINT i = 0; i < l->VgpuBltCount; i++) {
      HRESULT hr = gpuDone ? vgpu_blt12_fill(l->VgpuBlt[i], l->VgpuBltSlot[i]) : HRESULT_FROM_WIN32(WAIT_TIMEOUT);
      static LONG n, failures;
      if (FAILED(hr)) {
         if (InterlockedIncrement(&failures) <= 4)
            TR_LOG("12.Blt: frame not filled 0x%08lx; the window keeps an older frame", (unsigned long)hr);
      } else {
         const LONG k = InterlockedIncrement(&n);
         if (k <= 4 || !(k & 1023))
            TR_LOG("12.Blt: frame #%ld %ux%u alloc=0x%x", (long)k, l->VgpuBlt[i]->width,
                   l->VgpuBlt[i]->height, l->VgpuBlt[i]->coherent[l->VgpuBltSlot[i]]);
      }
   }
   /* A replayed list repeats only the GPU copy; its present already has its pixels. */
   vgpuBlt12Discard(l);
}

void
vgpuBlt12Discard(PTRITON12_LIST l)
{
   for (UINT i = 0; i < l->VgpuBltCount; i++) {
      vgpu_blt12_unref(l->VgpuBlt[i]);
      l->VgpuBlt[i] = NULL;
   }
   l->VgpuBltCount = 0;
}

void
vgpuBlt12ReleaseResource(PTRITON12_RESOURCE r)
{
   vgpu_blt12_unref(r->VgpuBlt);
   r->VgpuBlt = NULL;
}
