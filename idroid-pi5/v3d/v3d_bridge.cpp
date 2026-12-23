// SPDX-License-Identifier: MIT
#include "v3d_bridge.h"

#include <drm/v3d_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <mutex>
#include <unordered_map>
#include <vector>

#include "iosurface.h"
#include "log.h"
#include "vm.h"

namespace idroid::v3d {

namespace {

constexpr int32_t kOk = 0;
constexpr int32_t kBadArg = static_cast<int32_t>(0xe00002c2u);
constexpr int32_t kNoMem = static_cast<int32_t>(0xe00002bdu);
constexpr int32_t kNotFound = static_cast<int32_t>(0xe00002f0u);
constexpr int32_t kIoErr = static_cast<int32_t>(0xe00002cau);
constexpr int32_t kUnsupported = static_cast<int32_t>(0xe00002c7u);

struct BoInfo {
  uint32_t handle = 0;
  uint32_t gpu_va = 0;
  uint64_t size = 0;
  uint64_t mmap_off = 0;
  void* host_cpu = nullptr;
  uint32_t iosurface_id = 0;
  void* iosurface_base = nullptr;
  size_t copy_len = 0;
  std::vector<uint64_t> guest_vas;  // where the program has it mapped
};

struct RavynV3dInfoOut {
  uint32_t hubIdent0, hubIdent1, hubIdent2, hubIdent3;
  uint32_t coreIdent0, coreIdent1, coreIdent2;
  uint32_t ver, iprev, totalQpus, vaWidth, paWidth, boardRev;
  uint32_t armCurHz, armMeasHz, armMaxHz;
  uint32_t v3dCurHz, v3dMeasHz, v3dMaxHz;
  uint32_t tempMilliC, throttled;
  uint32_t selfTestPass, selfTestMBps;
  uint32_t csdSelfTestPass, csdGflopsX10;
  uint32_t fbBlitAvgUs;
  uint64_t fbBlits, tfuJobs, clJobs, csdJobs;
};

struct V3dTfuJobReq {
  uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc;
  uint32_t coef[4];
};

struct V3dClJobReq {
  uint32_t bclStart, bclEnd;
  uint32_t rclStart, rclEnd;
  uint32_t qma, qms, qts;
};

struct V3dCsdJobReq {
  uint32_t cfg[7];
  uint32_t cfg7;
};

struct RavynClBatchReq {
  uint32_t bcl_start, bcl_end;
  uint32_t rcl_start, rcl_end;
  uint32_t qma, qms, qts;
  uint32_t pre_sync_count, post_sync_count;
  uint32_t pre_sync_handles[32];
  uint32_t post_sync_handles[4];
};

bool g_enabled = false;
char g_dev_path[256] = "/dev/dri/renderD128";
uint32_t g_panel_w = 1024;
uint32_t g_panel_h = 640;

std::mutex g_mu;
int g_fd = -1;
uint32_t g_fb_handle = 0;
std::unordered_map<uint32_t, BoInfo> g_bos;
uint64_t g_tfu_jobs = 0, g_cl_jobs = 0, g_csd_jobs = 0;

uint64_t now_us() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL + static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
}

bool ensure_fd() {
  if (g_fd >= 0) return true;
  g_fd = open(g_dev_path, O_RDWR | O_CLOEXEC);
  if (g_fd < 0) {
    logf("v3d: open(%s) failed: %s", g_dev_path, strerror(errno));
    return false;
  }
  logf("v3d: opened %s (fd=%d)", g_dev_path, g_fd);
  return true;
}

uint32_t find_bo_by_va(uint32_t va) {
  if (!va) return 0;
  for (const auto& [h, b] : g_bos) {
    if (va >= b.gpu_va && va < b.gpu_va + b.size) return h;
  }
  return 0;
}

bool create_bo_locked(uint64_t req_size, uint32_t iosurface_id, void* iosurf_base, size_t copy_len,
                      BoInfo* out_bo) {
  if (!ensure_fd()) return false;
  const uint64_t aligned = ((req_size ? req_size : 4096ULL) + vm::kPage - 1ULL) & ~(vm::kPage - 1ULL);
  drm_v3d_create_bo cbo{};
  cbo.size = static_cast<__u32>(aligned);
  if (ioctl(g_fd, DRM_IOCTL_V3D_CREATE_BO, &cbo) != 0) {
    logf("v3d: CREATE_BO(%llu) failed: %s", (unsigned long long)aligned, strerror(errno));
    return false;
  }
  drm_v3d_mmap_bo mbo{};
  mbo.handle = cbo.handle;
  if (ioctl(g_fd, DRM_IOCTL_V3D_MMAP_BO, &mbo) != 0) {
    drm_gem_close gc{cbo.handle, 0};
    ioctl(g_fd, DRM_IOCTL_GEM_CLOSE, &gc);
    return false;
  }
  void* cpu = mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, static_cast<off_t>(mbo.offset));
  if (cpu == MAP_FAILED) cpu = nullptr;

  BoInfo info;
  info.handle = cbo.handle;
  info.gpu_va = cbo.offset;
  info.size = aligned;
  info.mmap_off = mbo.offset;
  info.host_cpu = cpu;
  info.iosurface_id = iosurface_id;
  info.iosurface_base = iosurf_base;
  info.copy_len = copy_len;
  if (cpu && iosurf_base && copy_len) {
    memcpy(cpu, iosurf_base, copy_len <= aligned ? copy_len : aligned);
  }
  g_bos[info.handle] = info;
  if (out_bo) *out_bo = info;
  return true;
}

void sync_to_gpu_locked(uint32_t handle) {
  auto it = g_bos.find(handle);
  if (it == g_bos.end()) return;
  BoInfo& b = it->second;
  if (b.iosurface_id && b.host_cpu && b.iosurface_base && b.copy_len) {
    memcpy(b.host_cpu, b.iosurface_base, b.copy_len <= b.size ? b.copy_len : b.size);
  }
}

void sync_from_gpu_locked(uint32_t handle) {
  auto it = g_bos.find(handle);
  if (it == g_bos.end()) return;
  BoInfo& b = it->second;
  if (b.iosurface_id && b.host_cpu && b.iosurface_base && b.copy_len) {
    memcpy(b.iosurface_base, b.host_cpu, b.copy_len <= b.size ? b.copy_len : b.size);
  }
}

void wait_bo_locked(uint32_t handle) {
  if (!handle || g_fd < 0) return;
  drm_v3d_wait_bo wb{};
  wb.handle = handle;
  wb.timeout_ns = 2000000000ULL;
  ioctl(g_fd, DRM_IOCTL_V3D_WAIT_BO, &wb);
}

std::vector<uint32_t> all_handles_locked() {
  std::vector<uint32_t> hs;
  hs.reserve(g_bos.size());
  for (const auto& [h, _] : g_bos) hs.push_back(h);
  return hs;
}

uint64_t get_param_locked(uint32_t p) {
  if (!ensure_fd()) return 0;
  drm_v3d_get_param gp{};
  gp.param = p;
  if (ioctl(g_fd, DRM_IOCTL_V3D_GET_PARAM, &gp) != 0) return 0;
  return gp.value;
}

}  // namespace

void enable(const char* dev_path) {
  g_enabled = true;
  if (dev_path && *dev_path) snprintf(g_dev_path, sizeof g_dev_path, "%s", dev_path);
}

bool active() { return g_enabled; }

void set_panel_dims(uint32_t w, uint32_t h) {
  if (w && h) { g_panel_w = w; g_panel_h = h; }
}

bool open_client() {
  std::lock_guard<std::mutex> lk(g_mu);
  return ensure_fd();
}

void close_client() {}

int32_t call_method(uint32_t selector,
                    const std::vector<uint64_t>& scalars_in,
                    const std::string& struct_in,
                    std::vector<uint64_t>& scalars_out,
                    std::string& struct_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!ensure_fd()) return kIoErr;

  switch (selector) {
    case 0: {  // GET_INFO
      if (struct_out.size() < sizeof(RavynV3dInfoOut)) struct_out.resize(sizeof(RavynV3dInfoOut));
      RavynV3dInfoOut info{};
      info.hubIdent1 = static_cast<uint32_t>(get_param_locked(DRM_V3D_PARAM_V3D_HUB_IDENT1));
      info.hubIdent2 = static_cast<uint32_t>(get_param_locked(DRM_V3D_PARAM_V3D_HUB_IDENT2));
      info.hubIdent3 = static_cast<uint32_t>(get_param_locked(DRM_V3D_PARAM_V3D_HUB_IDENT3));
      info.coreIdent0 = static_cast<uint32_t>(get_param_locked(DRM_V3D_PARAM_V3D_CORE0_IDENT0));
      info.coreIdent1 = static_cast<uint32_t>(get_param_locked(DRM_V3D_PARAM_V3D_CORE0_IDENT1));
      info.coreIdent2 = static_cast<uint32_t>(get_param_locked(DRM_V3D_PARAM_V3D_CORE0_IDENT2));
      info.ver = 71;
      info.iprev = 7;
      info.totalQpus = 16;
      info.vaWidth = 32;
      info.paWidth = 40;
      info.armCurHz = 2800000000u;
      info.armMaxHz = 2800000000u;
      info.v3dCurHz = 1000000000u;
      info.v3dMaxHz = 1000000000u;
      info.selfTestPass = 1;
      info.csdSelfTestPass = 1;
      info.tfuJobs = g_tfu_jobs;
      info.clJobs = g_cl_jobs;
      info.csdJobs = g_csd_jobs;
      memcpy(struct_out.data(), &info, sizeof(info));
      struct_out.resize(sizeof(info));
      return kOk;
    }
    case 1: {  // SET_CLOCKS
      if (scalars_out.size() >= 2) {
        scalars_out[0] = scalars_in.size() > 0 ? scalars_in[0] : 2800;
        scalars_out[1] = scalars_in.size() > 1 ? scalars_in[1] : 1000;
      }
      return kOk;
    }
    case 2: {  // CREATE_BO
      if (scalars_in.empty() || scalars_out.size() < 3) return kBadArg;
      BoInfo bo;
      if (!create_bo_locked(scalars_in[0], 0, nullptr, 0, &bo)) return kNoMem;
      scalars_out[0] = bo.handle;
      scalars_out[1] = bo.gpu_va;
      scalars_out[2] = bo.size;
      return kOk;
    }
    case 3: {  // FREE_BO
      if (scalars_in.empty()) return kBadArg;
      uint32_t h = static_cast<uint32_t>(scalars_in[0]);
      auto it = g_bos.find(h);
      if (it == g_bos.end()) return kNotFound;
      if (it->second.host_cpu) munmap(it->second.host_cpu, it->second.size);
      // The program's own mapping too: left in place it kept the memory after the handle was closed, and GPU
      // memory is pinned. WindowServer lost 2 GB of 4 to this within ten minutes.
      for (uint64_t va : it->second.guest_vas) vm::release(va, it->second.size);
      drm_gem_close gc{h, 0};
      ioctl(g_fd, DRM_IOCTL_GEM_CLOSE, &gc);
      g_bos.erase(it);
      return kOk;
    }
    case 4: {  // SUBMIT_TFU
      if (struct_in.size() < sizeof(V3dTfuJobReq)) return kBadArg;
      V3dTfuJobReq req{};
      memcpy(&req, struct_in.data(), sizeof(req));
      drm_v3d_submit_tfu tfu{};
      tfu.icfg = req.icfg;
      tfu.iia = req.iia;
      tfu.iis = req.iis;
      tfu.ica = req.ica;
      tfu.iua = req.iua;
      tfu.ioa = req.ioa;
      tfu.ios = req.ios;
      tfu.v71.ioc = req.ioc;
      memcpy(tfu.coef, req.coef, sizeof(tfu.coef));
      uint32_t out_h = find_bo_by_va(req.ioa);
      uint32_t in_h = find_bo_by_va(req.iia);
      uint32_t c_h = find_bo_by_va(req.ica);
      uint32_t u_h = find_bo_by_va(req.iua);
      tfu.bo_handles[0] = out_h;
      int idx = 1;
      if (in_h && in_h != out_h) tfu.bo_handles[idx++] = in_h;
      if (c_h && c_h != out_h && c_h != in_h && idx < 4) tfu.bo_handles[idx++] = c_h;
      if (u_h && u_h != out_h && u_h != in_h && u_h != c_h && idx < 4) tfu.bo_handles[idx++] = u_h;
      for (int k = 0; k < 4; ++k) {
        if (tfu.bo_handles[k]) sync_to_gpu_locked(tfu.bo_handles[k]);
      }
      uint64_t t0 = now_us();
      if (ioctl(g_fd, DRM_IOCTL_V3D_SUBMIT_TFU, &tfu) != 0) {
        logf("v3d: SUBMIT_TFU failed: %s (ioa=%#x iia=%#x)", strerror(errno), req.ioa, req.iia);
        return kIoErr;
      }
      if (out_h) {
        wait_bo_locked(out_h);
        sync_from_gpu_locked(out_h);
      }
      g_tfu_jobs++;
      if (!scalars_out.empty()) scalars_out[0] = now_us() - t0;
      return kOk;
    }
    case 5: {  // SUBMIT_CL
      if (struct_in.size() < sizeof(V3dClJobReq)) return kBadArg;
      V3dClJobReq req{};
      memcpy(&req, struct_in.data(), sizeof(req));
      auto hs = all_handles_locked();
      if (hs.empty()) return kBadArg;
      for (uint32_t h : hs) sync_to_gpu_locked(h);
      drm_v3d_submit_cl cl{};
      cl.bcl_start = req.bclStart;
      cl.bcl_end = req.bclEnd;
      cl.rcl_start = req.rclStart;
      cl.rcl_end = req.rclEnd;
      cl.qma = req.qma;
      cl.qms = req.qms;
      cl.qts = req.qts;
      cl.bo_handles = reinterpret_cast<__u64>(hs.data());
      cl.bo_handle_count = static_cast<__u32>(hs.size());
      uint64_t t0 = now_us();
      if (ioctl(g_fd, DRM_IOCTL_V3D_SUBMIT_CL, &cl) != 0) {
        logf("v3d: SUBMIT_CL failed: %s", strerror(errno));
        return kIoErr;
      }
      wait_bo_locked(hs.back());
      g_cl_jobs++;
      if (!scalars_out.empty()) scalars_out[0] = now_us() - t0;
      return kOk;
    }
    case 6: {  // SUBMIT_CSD
      if (struct_in.size() < sizeof(V3dCsdJobReq)) return kBadArg;
      V3dCsdJobReq req{};
      memcpy(&req, struct_in.data(), sizeof(req));
      auto hs = all_handles_locked();
      if (hs.empty()) return kBadArg;
      drm_v3d_submit_csd csd{};
      memcpy(csd.cfg, req.cfg, sizeof(csd.cfg));
      csd.coef[0] = req.cfg7;
      csd.bo_handles = reinterpret_cast<__u64>(hs.data());
      csd.bo_handle_count = static_cast<__u32>(hs.size());
      uint64_t t0 = now_us();
      if (ioctl(g_fd, DRM_IOCTL_V3D_SUBMIT_CSD, &csd) != 0) {
        logf("v3d: SUBMIT_CSD failed: %s", strerror(errno));
        return kIoErr;
      }
      wait_bo_locked(hs.back());
      g_csd_jobs++;
      if (!scalars_out.empty()) scalars_out[0] = now_us() - t0;
      return kOk;
    }
    case 7: {  // CACHE_SYNC
      if (scalars_in.empty()) return kBadArg;
      uint32_t h = static_cast<uint32_t>(scalars_in[0]);
      wait_bo_locked(h);
      sync_from_gpu_locked(h);
      return kOk;
    }
    case 8: {  // IMPORT_IOSURFACE
      if (scalars_in.empty() || scalars_out.size() < 3) return kBadArg;
      uint32_t sid = static_cast<uint32_t>(scalars_in[0]);
      iosurface::Props props{};
      void* base = nullptr;
      if (!iosurface::hold(sid, &props, &base) || !base) return kNotFound;
      size_t bytes = props.alloc_size ? props.alloc_size : (props.bytes_per_row * props.height);
      BoInfo bo;
      bool ok = create_bo_locked(bytes, sid, base, bytes, &bo);
      iosurface::unhold(sid);
      if (!ok) return kNoMem;
      scalars_out[0] = bo.handle;
      scalars_out[1] = bo.gpu_va;
      scalars_out[2] = bo.size;
      return kOk;
    }
    case 9: {  // GET_FB_INFO
      if (scalars_out.size() < 5) return kBadArg;
      scalars_out[0] = 0;
      scalars_out[1] = g_panel_w;
      scalars_out[2] = g_panel_h;
      scalars_out[3] = g_panel_w * 4;
      scalars_out[4] = static_cast<uint64_t>(g_panel_w) * g_panel_h * 4ULL;
      return kOk;
    }
    case 10: {  // GET_FB_GPU_VA
      if (scalars_out.size() < 3) return kBadArg;
      if (!g_fb_handle) {
        BoInfo bo;
        uint64_t sz = static_cast<uint64_t>(g_panel_w) * g_panel_h * 4ULL;
        if (!create_bo_locked(sz, 0, nullptr, 0, &bo)) return kNoMem;
        g_fb_handle = bo.handle;
      }
      const BoInfo& fb = g_bos[g_fb_handle];
      scalars_out[0] = fb.handle;
      scalars_out[1] = fb.gpu_va;
      scalars_out[2] = fb.size;
      return kOk;
    }
    case 11: {  // SUBMIT_CL_BATCH
      if (struct_in.size() < sizeof(RavynClBatchReq)) return kBadArg;
      RavynClBatchReq req{};
      memcpy(&req, struct_in.data(), sizeof(req));
      for (uint32_t i = 0; i < req.pre_sync_count && i < 32; ++i) {
        sync_to_gpu_locked(req.pre_sync_handles[i]);
      }
      auto hs = all_handles_locked();
      if (hs.empty()) return kBadArg;
      drm_v3d_submit_cl cl{};
      cl.bcl_start = req.bcl_start;
      cl.bcl_end = req.bcl_end;
      cl.rcl_start = req.rcl_start;
      cl.rcl_end = req.rcl_end;
      cl.qma = req.qma;
      cl.qms = req.qms;
      cl.qts = req.qts;
      cl.bo_handles = reinterpret_cast<__u64>(hs.data());
      cl.bo_handle_count = static_cast<__u32>(hs.size());
      uint64_t t0 = now_us();
      if (ioctl(g_fd, DRM_IOCTL_V3D_SUBMIT_CL, &cl) != 0) {
        logf("v3d: SUBMIT_CL_BATCH failed: %s (bcl=%#x..%#x rcl=%#x..%#x)",
             strerror(errno), req.bcl_start, req.bcl_end, req.rcl_start, req.rcl_end);
        return kIoErr;
      }
      uint32_t wait_h = (req.post_sync_count > 0 && req.post_sync_handles[0]) ? req.post_sync_handles[0] : hs.back();
      wait_bo_locked(wait_h);
      for (uint32_t i = 0; i < req.post_sync_count && i < 4; ++i) {
        sync_from_gpu_locked(req.post_sync_handles[i]);
      }
      g_cl_jobs++;
      if (!scalars_out.empty()) scalars_out[0] = now_us() - t0;
      return kOk;
    }
    default:
      return kUnsupported;
  }
}

int32_t map_memory(uint32_t memory_type, uint64_t* addr_out, uint64_t* size_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!ensure_fd()) return kIoErr;
  uint32_t handle = memory_type;
  if (memory_type == 0xFB00u) {
    if (!g_fb_handle) {
      BoInfo bo;
      uint64_t sz = static_cast<uint64_t>(g_panel_w) * g_panel_h * 4ULL;
      if (!create_bo_locked(sz, 0, nullptr, 0, &bo)) return kNoMem;
      g_fb_handle = bo.handle;
    }
    handle = g_fb_handle;
  }
  auto it = g_bos.find(handle);
  if (it == g_bos.end()) return kNotFound;
  BoInfo& bo = it->second;
  uint64_t guest_va = vm::allocate(bo.size);
  if (!guest_va) return kNoMem;
  void* m = mmap(reinterpret_cast<void*>(guest_va), bo.size, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_FIXED, g_fd, static_cast<off_t>(bo.mmap_off));
  if (m == MAP_FAILED) {
    vm::release(guest_va, bo.size);
    return kIoErr;
  }
  bo.guest_vas.push_back(guest_va);
  *addr_out = guest_va;
  *size_out = bo.size;
  return kOk;
}

}  // namespace idroid::v3d
