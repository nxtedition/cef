// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "tests/shared/browser/video_pattern_linux.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tests/shared/browser/gbm_linux.h"

namespace client {
namespace {

// Allocate explicitly as DRM ARGB8888. Exporting an ordinary GL_RGBA8
// texture instead can give ABGR8888 even with GL_BGRA as the upload format.
bool Allocate(const gl::Api* api,
              gl::EGLDisplay display,
              CefSharedVideoFrameDescriptor& d) {
  const auto* gbm = Gbm::Get();
  auto node = GetRenderNode(api, display);
  if (!gbm || node.empty()) {
    return false;
  }
  int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  auto* device = gbm->create_device(fd);
  if (device) {
    auto* bo = gbm->bo_create(device, d.width, d.height, gl::kDrmFormatArgb8888,
                              kGbmBoUseRendering);
    if (bo) {
      if (gbm->bo_get_plane_count(bo) == 1) {
        d.dma_buf_fd = gbm->bo_get_fd(bo);
        d.stride = gbm->bo_get_stride(bo);
        d.offset = gbm->bo_get_offset(bo, 0);
        d.modifier = gbm->bo_get_modifier(bo);
      }
      gbm->bo_destroy(bo);
    }
    gbm->device_destroy(device);
  }
  close(fd);
  struct stat st;
  if (d.dma_buf_fd < 0 || fstat(d.dma_buf_fd, &st) || st.st_size <= 0) {
    return false;
  }
  d.allocation_size = st.st_size;
  return true;
}

bool Draw(const gl::Api* api,
          gl::EGLDisplay display,
          const CefSharedVideoFrameDescriptor& d) {
  auto scissor = reinterpret_cast<void (*)(int, int, int, int)>(
      api->eglGetProcAddress("glScissor"));
  if (!scissor) {
    return false;
  }
  auto image =
      ImportDmaBuf(api, display, d.width, d.height, gl::kDrmFormatArgb8888,
                   d.dma_buf_fd, d.offset, d.stride, d.modifier);
  if (!image) {
    return false;
  }
  gl::GLuint texture = 0;
  gl::GLuint fbo = 0;
  api->glGenTextures(1, &texture);
  api->glBindTexture(gl::kGlTexture2D, texture);
  api->glEGLImageTargetTexture2DOES(gl::kGlTexture2D, image);
  api->glGenFramebuffers(1, &fbo);
  api->glBindFramebuffer(gl::kGlFramebuffer, fbo);
  api->glFramebufferTexture2D(gl::kGlFramebuffer, gl::kGlColorAttachment0,
                              gl::kGlTexture2D, texture, 0);
  bool ok = api->glCheckFramebufferStatus(gl::kGlFramebuffer) ==
            gl::kGlFramebufferComplete;
  if (ok) {
    // GL row zero is the first row in memory, displayed at the top.
    api->glEnable(gl::kGlScissorTest);
    for (int i = 0; i < 4; ++i) {
      scissor((i % 2) * d.width / 2, (i / 2) * d.height / 2, d.width / 2,
              d.height / 2);
      api->glClearColor(i == 0 || i == 3, i == 1 || i == 3, i >= 2, 1);
      api->glClear(gl::kGlColorBufferBit);
    }
    api->glFinish();  // No acquire fence is necessary for this one-shot frame.
    ok = api->glGetError() == gl::kGlNoError;
  }
  api->glDeleteFramebuffers(1, &fbo);
  api->glDeleteTextures(1, &texture);
  api->eglDestroyImageKHR(display, image);
  return ok;
}

}  // namespace

std::unique_ptr<VideoPattern> VideoPattern::Create(int width, int height) {
  const auto* api = gl::GetApi();
  if (!api || api->eglGetCurrentContext()) {
    return nullptr;
  }
  auto display = api->eglGetPlatformDisplay(gl::kEglPlatformSurfacelessMesa,
                                            nullptr, nullptr);
  if (!display || !api->eglInitialize(display, nullptr, nullptr) ||
      !gl::SupportsDmaBufImport(display)) {
    return nullptr;
  }
  auto result = std::unique_ptr<VideoPattern>(new VideoPattern);
  auto& d = result->descriptor_;
  d.width = width;
  d.height = height;
  d.timestamp_us = 1234567;
  d.format = CEF_SHARED_VIDEO_FORMAT_BGRA8;
  d.color_space = CEF_SHARED_VIDEO_COLOR_SPACE_SRGB;
  if (!Allocate(api, display, d)) {
    return nullptr;
  }
  auto context = gl::CreateContext(display, nullptr);
  if (!context) {
    return nullptr;
  }
  bool ok = api->eglMakeCurrent(display, nullptr, nullptr, context) &&
            Draw(api, display, d);
  api->eglMakeCurrent(display, nullptr, nullptr, nullptr);
  api->eglDestroyContext(display, context);
  return ok ? std::move(result) : nullptr;
}

VideoPattern::~VideoPattern() {
  if (descriptor_.dma_buf_fd >= 0) {
    close(descriptor_.dma_buf_fd);
  }
}

}  // namespace client
#endif
