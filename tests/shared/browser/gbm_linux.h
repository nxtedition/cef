// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CEF_TESTS_SHARED_BROWSER_GBM_LINUX_H_
#define CEF_TESTS_SHARED_BROWSER_GBM_LINUX_H_
#pragma once

#include <dlfcn.h>

#include <string>
#include <vector>

#include "tests/shared/browser/osr_gl_linux.h"

namespace client {

// Minimal libgbm interface, loaded at runtime.
struct Gbm {
  void* (*create_device)(int);
  void (*device_destroy)(void*);
  void* (*bo_create)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
  void (*bo_destroy)(void*);
  int (*bo_get_fd)(void*);
  uint32_t (*bo_get_stride)(void*);
  uint32_t (*bo_get_offset)(void*, int);
  uint64_t (*bo_get_modifier)(void*);
  int (*bo_get_plane_count)(void*);
  void* (*bo_map)(void*,
                  uint32_t,
                  uint32_t,
                  uint32_t,
                  uint32_t,
                  uint32_t,
                  uint32_t*,
                  void**);
  void (*bo_unmap)(void*, void*);

  static const Gbm* Get() {
    static const Gbm* const gbm = []() -> const Gbm* {
      void* library = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
      if (!library) {
        return nullptr;
      }
      auto* result = new Gbm();
#define LOAD(field, name)                                              \
  result->field =                                                      \
      reinterpret_cast<decltype(result->field)>(dlsym(library, name)); \
  if (!result->field) {                                                \
    return nullptr;                                                    \
  }
      LOAD(create_device, "gbm_create_device");
      LOAD(device_destroy, "gbm_device_destroy");
      LOAD(bo_create, "gbm_bo_create");
      LOAD(bo_destroy, "gbm_bo_destroy");
      LOAD(bo_get_fd, "gbm_bo_get_fd");
      LOAD(bo_get_stride, "gbm_bo_get_stride");
      LOAD(bo_get_offset, "gbm_bo_get_offset");
      LOAD(bo_get_modifier, "gbm_bo_get_modifier");
      LOAD(bo_get_plane_count, "gbm_bo_get_plane_count");
      LOAD(bo_map, "gbm_bo_map");
      LOAD(bo_unmap, "gbm_bo_unmap");
#undef LOAD
      return result;
    }();
    return gbm;
  }
};

constexpr uint32_t kGbmBoUseRendering = 1 << 2;
constexpr uint32_t kGbmBoTransferWrite = 1 << 1;

// Returns the DRM render node used by |display|, or an empty string.
inline std::string GetRenderNode(const gl::Api* api, gl::EGLDisplay display) {
  auto* query_display = reinterpret_cast<gl::EGLBoolean (*)(
      gl::EGLDisplay, gl::EGLint, gl::EGLAttrib*)>(
      api->eglGetProcAddress("eglQueryDisplayAttribEXT"));
  auto* query_device = reinterpret_cast<const char* (*)(void*, gl::EGLint)>(
      api->eglGetProcAddress("eglQueryDeviceStringEXT"));
  gl::EGLAttrib device = 0;
  if (!query_display || !query_device ||
      !query_display(display, gl::kEglDeviceExt, &device) || !device) {
    return std::string();
  }
  const char* node = query_device(reinterpret_cast<void*>(device),
                                  gl::kEglDrmRenderNodeFileExt);
  if (!node) {
    node =
        query_device(reinterpret_cast<void*>(device), gl::kEglDrmDeviceFileExt);
  }
  return node ? node : std::string();
}

// Import a single-plane GBM allocation into EGL without mapping it.
inline gl::EGLImage ImportDmaBuf(const gl::Api* api,
                                 gl::EGLDisplay display,
                                 int width,
                                 int height,
                                 uint32_t fourcc,
                                 int fd,
                                 uint64_t offset,
                                 uint32_t stride,
                                 uint64_t modifier) {
  std::vector<gl::EGLint> attrs = {gl::kEglWidth,
                                   width,
                                   gl::kEglHeight,
                                   height,
                                   gl::kEglLinuxDrmFourcc,
                                   static_cast<int>(fourcc),
                                   gl::kEglDmaBufPlaneFd[0],
                                   fd,
                                   gl::kEglDmaBufPlanePitch[0],
                                   static_cast<int>(stride),
                                   gl::kEglDmaBufPlaneOffset[0],
                                   static_cast<int>(offset)};
  if (modifier != gl::kDrmFormatModInvalid &&
      gl::HasExtension(display, "EGL_EXT_image_dma_buf_import_modifiers")) {
    attrs.insert(
        attrs.end(),
        {gl::kEglDmaBufPlaneModifierLo[0], static_cast<int>(modifier),
         gl::kEglDmaBufPlaneModifierHi[0], static_cast<int>(modifier >> 32)});
  } else if (modifier != gl::kDrmFormatModInvalid && modifier != 0) {
    // Never silently interpret a tiled allocation as linear.
    return gl::kNoImage;
  }
  attrs.push_back(gl::kEglNone);
  return api->eglCreateImageKHR(display, nullptr, gl::kEglLinuxDmaBuf, nullptr,
                                attrs.data());
}

}  // namespace client

#endif  // CEF_TESTS_SHARED_BROWSER_GBM_LINUX_H_
