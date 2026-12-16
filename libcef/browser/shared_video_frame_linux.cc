// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cef/libcef/browser/shared_video_frame_linux.h"

#include <fcntl.h>
#include <linux/magic.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>

#include <algorithm>
#include <limits>
#include <utility>

#include "base/files/scoped_file.h"
#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "base/posix/eintr_wrapper.h"
#include "base/task/single_thread_task_runner.h"
#include "base/timer/timer.h"
#include "base/trace_event/trace_event.h"
#include "content/public/browser/gpu_data_manager.h"
#include "content/public/browser/gpu_utils.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/weak_document_ptr.h"
#include "content/public/common/gpu_stream_constants.h"
#include "gpu/GLES2/gl2extchromium.h"
#include "gpu/command_buffer/client/client_shared_image.h"
#include "gpu/command_buffer/client/context_support.h"
#include "gpu/command_buffer/client/gles2_interface.h"
#include "gpu/command_buffer/client/shared_image_interface.h"
#include "gpu/ipc/client/gpu_channel_host.h"
#include "media/base/limits.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "services/viz/public/cpp/gpu/context_provider_command_buffer.h"
#include "ui/gfx/gpu_memory_buffer_handle.h"
#include "ui/gfx/native_pixmap_handle.h"

namespace {

constexpr size_t kMaxPending = 3;
using Result = cef::mojom::VideoFrameResult;

base::ScopedFD Duplicate(int fd) {
  return base::ScopedFD(HANDLE_EINTR(fcntl(fd, F_DUPFD_CLOEXEC, 0)));
}

// SYNC_IOC_FILE_INFO rejects ordinary pollable FDs. Zero means pending.
int FenceStatus(int fd) {
  sync_file_info info = {};
  return HANDLE_EINTR(ioctl(fd, SYNC_IOC_FILE_INFO, &info)) == 0 ? info.status
                                                                 : -1;
}

bool ValidLayout(const CefSharedVideoFrameDescriptor& d) {
  return d.size == sizeof(cef_shared_video_frame_descriptor_t) &&
         d.format == CEF_SHARED_VIDEO_FORMAT_BGRA8 &&
         d.color_space == CEF_SHARED_VIDEO_COLOR_SPACE_SRGB && d.width > 0 &&
         d.width <= media::limits::kMaxDimension && d.height > 0 &&
         d.height <= media::limits::kMaxDimension &&
         d.width * d.height <= media::limits::kMaxCanvas &&
         d.stride >= 4u * d.width &&
         d.stride <= std::numeric_limits<int>::max() &&
         d.offset <= std::numeric_limits<int>::max() &&
         d.offset < d.allocation_size &&
         uint64_t{d.stride} * d.height <= d.allocation_size - d.offset &&
         d.allocation_size <= std::numeric_limits<size_t>::max() &&
         d.dma_buf_fd >= 0 && d.acquire_fence_fd >= -1 &&
         d.timestamp_us != std::numeric_limits<int64_t>::min() &&
         d.timestamp_us != std::numeric_limits<int64_t>::max();
}

}  // namespace

class CefSharedVideoFrameQueue::Submission final
    : public cef::mojom::VideoFrameRelease {
 public:
  Submission(CefSharedVideoFrameQueue& queue,
             content::RenderFrameHost& host,
             gfx::NativePixmapHandle pixmap,
             base::ScopedFD fence,
             const CefSharedVideoFrameDescriptor& d,
             CefRefPtr<CefSharedVideoFrameCallback> callback)
      : queue_(queue),
        document_(host.GetWeakDocumentPtr()),
        pixmap_(std::move(pixmap)),
        fence_(std::move(fence)),
        size_(d.width, d.height),
        timestamp_(d.timestamp_us),
        callback_(std::move(callback)) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&Submission::Acquire, weak_.GetWeakPtr()));
  }

  ~Submission() override {
    if (query_ && !provider_->IsLost()) {
      provider_->ContextGL()->DeleteQueriesEXT(1, &query_);
    }
    // A pipe teardown can destroy all submissions, including ones whose
    // callbacks are still sitting in a GPU or Mojo queue.
    if (callback_) {
      Notify(CEF_SHARED_VIDEO_DOCUMENT_LOST, false);
    }
  }

 private:
  content::RenderFrameHost* Target() const {
    auto* host = document_.AsRenderFrameHostIfValid();
    return host && host->IsActive() && host->IsRenderFrameLive() &&
                   queue_->remote_->is_connected()
               ? host
               : nullptr;
  }

  void Acquire() {
    if (!Target()) {
      return Finish(CEF_SHARED_VIDEO_DOCUMENT_LOST);
    }
    if (fence_.is_valid()) {
      int status = FenceStatus(fence_.get());
      if (status < 0 || base::TimeTicks::Now() >= deadline_) {
        return Finish(CEF_SHARED_VIDEO_FAILED);
      }
      if (!status) {
        timer_.Start(FROM_HERE, base::Milliseconds(2), this,
                     &Submission::Acquire);
        return;
      }
      fence_.reset();
    }
    if (!content::GpuDataManager::GetInstance()
             ->HardwareAccelerationEnabled()) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    timer_.Start(FROM_HERE, base::Milliseconds(250), this, &Submission::Check);
    if (queue_->provider_ && !queue_->provider_->IsLost()) {
      return Import();
    }
    auto* factory = content::GetGpuChannelEstablishFactory();
    if (!factory) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    factory->EstablishGpuChannel(
        base::BindOnce(&Submission::OnChannel, weak_.GetWeakPtr()));
  }

  void Check() {
    if (!Target()) {
      return Finish(CEF_SHARED_VIDEO_DOCUMENT_LOST);
    }
    if ((provider_ && provider_->IsLost()) ||
        base::TimeTicks::Now() >= deadline_) {
      return Finish(CEF_SHARED_VIDEO_FAILED);
    }
    timer_.Start(FROM_HERE, base::Milliseconds(250), this, &Submission::Check);
  }

  void OnChannel(scoped_refptr<gpu::GpuChannelHost> channel) {
    if (!channel) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    if (!queue_->provider_ || queue_->provider_->IsLost()) {
      auto provider = viz::ContextProviderCommandBuffer::CreateForGL(
          std::move(channel), content::kGpuStreamIdDefault,
          content::kGpuStreamPriorityUI,
          GURL("chrome://gpu/CefSharedVideoFrame"),
          viz::command_buffer_metrics::ContextType::MEDIA);
      if (!provider ||
          provider->BindToCurrentSequence() != gpu::ContextResult::kSuccess) {
        return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
      }
      queue_->provider_ = std::move(provider);
    }
    Import();
  }

  void Import() {
    TRACE_EVENT("gpu", "CEF.SharedVideoFrame.Import", "timestamp_us",
                timestamp_);
    if (!Target()) {
      return Finish(CEF_SHARED_VIDEO_DOCUMENT_LOST);
    }
    provider_ = queue_->provider_;
    const auto& caps = provider_->ContextCapabilities();
    auto* sii = provider_->SharedImageInterface();
    if (!sii || sii->IsLost() || !caps.sync_query ||
        std::max(size_.width(), size_.height()) > caps.max_texture_size) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    // GLES2_WRITE allows a final exclusive access to join read fences across
    // GPU APIs. The producer's pixels are never modified.
    image_ =
        sii->CreateSharedImage({viz::SinglePlaneFormat::kBGRA_8888, size_,
                                gfx::ColorSpace::CreateSRGB(),
                                kTopLeft_GrSurfaceOrigin, kUnpremul_SkAlphaType,
                                gpu::SHARED_IMAGE_USAGE_DISPLAY_READ |
                                    gpu::SHARED_IMAGE_USAGE_RASTER_READ |
                                    gpu::SHARED_IMAGE_USAGE_GLES2_READ |
                                    gpu::SHARED_IMAGE_USAGE_GLES2_WRITE,
                                "CefSharedVideoFrame"},
                               gfx::GpuMemoryBufferHandle(std::move(pixmap_)));
    if (!image_ || image_->is_software() ||
        !image_->creation_sync_token().HasData()) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    // SharedImage creation is deferred. Force the GPU service to bind the
    // actual native backing and check for errors before sending a mailbox.
    texture_ = image_->CreateGLTexture(provider_->ContextGL());
    if (!texture_ || !texture_->id()) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    Barrier(true);
  }

  void Barrier(bool importing) {
    auto* gl = provider_->ContextGL();
    gl->GenQueriesEXT(1, &query_);
    if (!query_) {
      return Finish(CEF_SHARED_VIDEO_FAILED);
    }
    gl->BeginQueryEXT(GL_COMMANDS_COMPLETED_CHROMIUM, query_);
    auto token =
        gpu::SharedImageTexture::ScopedAccess::EndAccess(texture_->BeginAccess(
            image_->creation_sync_token(), /*readonly=*/importing));
    image_->UpdateDestructionSyncToken(token);
    gl->EndQueryEXT(GL_COMMANDS_COMPLETED_CHROMIUM);
    gl->Flush();
    provider_->ContextSupport()->SignalQuery(
        query_,
        base::BindOnce(&Submission::OnBarrier, weak_.GetWeakPtr(), importing));
  }

  void OnBarrier(bool importing) {
    if (provider_->IsLost()) {
      return Finish(importing ? CEF_SHARED_VIDEO_IMPORT_FAILED
                              : CEF_SHARED_VIDEO_FAILED);
    }
    auto* gl = provider_->ContextGL();
    GLuint available = 0;
    gl->GetQueryObjectuivEXT(query_, GL_QUERY_RESULT_AVAILABLE_EXT, &available);
    gl->DeleteQueriesEXT(1, &query_);
    query_ = 0;
    if (!available || gl->GetError() != GL_NO_ERROR ||
        gl->GetGraphicsResetStatusKHR() != GL_NO_ERROR || provider_->IsLost()) {
      return Finish(importing ? CEF_SHARED_VIDEO_IMPORT_FAILED
                              : CEF_SHARED_VIDEO_FAILED);
    }
    auto* host = Target();
    if (!host) {
      return Finish(CEF_SHARED_VIDEO_DOCUMENT_LOST);
    }
    if (!importing) {
      return Finish(status_, true);
    }
    // A retained JS clone may legitimately outlive any GPU operation timeout.
    deadline_ = base::TimeTicks::Max();
    (*queue_->remote_)
        ->DeliverVideoFrame(host->GetDocumentToken(), image_->Export(),
                            timestamp_, release_.BindNewPipeAndPassRemote());
    release_.set_disconnect_handler(
        base::BindOnce(&Submission::Finish, weak_.GetWeakPtr(),
                       CEF_SHARED_VIDEO_DOCUMENT_LOST, false));
  }

  void OnRelease(Result result,
                 const std::vector<gpu::SyncToken>& releases) override {
    release_.reset();
    if (result == Result::kDocumentLost || !Target()) {
      return Finish(CEF_SHARED_VIDEO_DOCUMENT_LOST);
    }
    if (result == Result::kImportFailed) {
      return Finish(CEF_SHARED_VIDEO_IMPORT_FAILED);
    }
    if (result == Result::kFailed || provider_->IsLost()) {
      return Finish(CEF_SHARED_VIDEO_FAILED);
    }
    status_ = result == Result::kHandled ? CEF_SHARED_VIDEO_HANDLED
                                         : CEF_SHARED_VIDEO_UNHANDLED;
    for (const auto& token : releases) {
      if (!token.HasData() || !token.verified_flush()) {
        return Finish(CEF_SHARED_VIDEO_FAILED);
      }
      provider_->ContextGL()->WaitSyncTokenCHROMIUM(token.GetConstData());
    }
    deadline_ = base::TimeTicks::Now() + base::Seconds(30);
    Barrier(false);
  }

  void Notify(cef_shared_video_frame_status_t status, bool safe) {
    TRACE_EVENT("gpu", "CEF.SharedVideoFrame.Complete", "timestamp_us",
                timestamp_, "safe", safe);
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&CefSharedVideoFrameCallback::OnComplete,
                                  std::move(callback_), status, safe));
  }

  void Finish(cef_shared_video_frame_status_t status, bool safe = false) {
    Notify(status, safe);
    auto& pending = queue_->pending_;
    pending.erase(
        std::ranges::find(pending, this, &std::unique_ptr<Submission>::get));
  }

  const raw_ref<CefSharedVideoFrameQueue> queue_;
  const content::WeakDocumentPtr document_;
  gfx::NativePixmapHandle pixmap_;
  base::ScopedFD fence_;
  const gfx::Size size_;
  const int64_t timestamp_;
  CefRefPtr<CefSharedVideoFrameCallback> callback_;
  mojo::Receiver<cef::mojom::VideoFrameRelease> release_{this};
  base::OneShotTimer timer_;
  base::TimeTicks deadline_ = base::TimeTicks::Now() + base::Seconds(30);
  scoped_refptr<viz::ContextProviderCommandBuffer> provider_;
  scoped_refptr<gpu::ClientSharedImage> image_;
  std::unique_ptr<gpu::SharedImageTexture> texture_;
  GLuint query_ = 0;
  cef_shared_video_frame_status_t status_ = CEF_SHARED_VIDEO_FAILED;
  base::WeakPtrFactory<Submission> weak_{this};
};

CefSharedVideoFrameQueue::CefSharedVideoFrameQueue(
    mojo::Remote<cef::mojom::RenderFrame>& remote)
    : remote_(remote) {}

CefSharedVideoFrameQueue::~CefSharedVideoFrameQueue() = default;

bool CefSharedVideoFrameQueue::Submit(
    content::RenderFrameHost& host,
    const CefSharedVideoFrameDescriptor& d,
    CefRefPtr<CefSharedVideoFrameCallback> callback) {
  if (pending_.size() >= kMaxPending || !ValidLayout(d)) {
    return false;
  }
  auto fd = Duplicate(d.dma_buf_fd);
  struct stat st;
  struct statfs fs;
  if (!fd.is_valid() || fstatfs(fd.get(), &fs) || fs.f_type != DMA_BUF_MAGIC ||
      fstat(fd.get(), &st) || st.st_size <= 0 ||
      d.allocation_size > static_cast<uint64_t>(st.st_size)) {
    return false;
  }
  base::ScopedFD fence;
  if (d.acquire_fence_fd >= 0) {
    fence = Duplicate(d.acquire_fence_fd);
    if (!fence.is_valid() || FenceStatus(fence.get()) < 0) {
      return false;
    }
  }
  gfx::NativePixmapHandle pixmap;
  pixmap.modifier = d.modifier;
  pixmap.planes.emplace_back(d.stride, d.offset, d.allocation_size - d.offset,
                             std::move(fd));
  pending_.push_back(
      std::make_unique<Submission>(*this, host, std::move(pixmap),
                                   std::move(fence), d, std::move(callback)));
  return true;
}
