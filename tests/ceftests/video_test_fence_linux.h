// Copyright 2026 The Chromium Embedded Framework Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CEF_TESTS_CEFTESTS_VIDEO_TEST_FENCE_LINUX_H_
#define CEF_TESTS_CEFTESTS_VIDEO_TEST_FENCE_LINUX_H_
#pragma once

#include <dlfcn.h>
#include <unistd.h>
#if __has_include(<vulkan/vulkan_core.h>)
#include <vulkan/vulkan_core.h>
#endif

#if defined(VK_VERSION_1_2) && defined(VK_KHR_external_fence_fd)

#include <utility>
#include <vector>

// Export a real pending sync_file without relying on the kernel debugfs
// sw_sync driver. Release the queue from the host with a timeline semaphore.
namespace video_test {

class TestFence {
 public:
  TestFence() = default;
  TestFence(const TestFence&) = delete;
  TestFence& operator=(const TestFence&) = delete;
  ~TestFence() {
    if (fd_ >= 0) {
      close(fd_);
    }
    if (device_) {
      Signal();
      wait_idle_(device_);
      if (fence_) {
        destroy_fence_(device_, fence_, nullptr);
      }
      if (gate_) {
        destroy_semaphore_(device_, gate_, nullptr);
      }
      destroy_device_(device_, nullptr);
    }
    if (instance_) {
      destroy_instance_(instance_, nullptr);
    }
    if (lib_) {
      dlclose(lib_);
    }
  }

  bool Create() {
    lib_ = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib_) {
      return false;
    }
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(lib_, "vkGetInstanceProcAddr"));
    if (!get) {
      return false;
    }
    auto create = reinterpret_cast<PFN_vkCreateInstance>(
        get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app};
    if (!create || create(&info, nullptr, &instance_) != VK_SUCCESS) {
      return false;
    }
#define PROC(name) reinterpret_cast<PFN_##name>(get(instance_, #name))
    destroy_instance_ = PROC(vkDestroyInstance);
    destroy_device_ = PROC(vkDestroyDevice);
    wait_idle_ = PROC(vkDeviceWaitIdle);
    destroy_semaphore_ = PROC(vkDestroySemaphore);
    destroy_fence_ = PROC(vkDestroyFence);
    signal_ = PROC(vkSignalSemaphore);
    uint32_t count = 0;
    auto enumerate = PROC(vkEnumeratePhysicalDevices);
    if (!signal_ || enumerate(instance_, &count, nullptr) != VK_SUCCESS ||
        !count) {
      return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance_, &count, devices.data()) != VK_SUCCESS) {
      return false;
    }
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount = 1,
        .pQueuePriorities = &priority};
    VkPhysicalDeviceTimelineSemaphoreFeatures features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE};
    const char* extension = VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME;
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &features,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = &extension};
    for (auto physical : devices) {
      VkDevice device = nullptr;
      if (PROC(vkCreateDevice)(physical, &device_info, nullptr, &device) ==
          VK_SUCCESS) {
        device_ = device;
        break;
      }
    }
    if (!device_) {
      return false;
    }
    auto export_fd = reinterpret_cast<PFN_vkGetFenceFdKHR>(
        PROC(vkGetDeviceProcAddr)(device_, "vkGetFenceFdKHR"));
    VkSemaphoreTypeCreateInfo type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo semaphore = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    constexpr auto handle_type = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
    VkExportFenceCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
        .handleTypes = handle_type};
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                               .pNext = &external};
    if (!export_fd ||
        PROC(vkCreateSemaphore)(device_, &semaphore, nullptr, &gate_) !=
            VK_SUCCESS ||
        PROC(vkCreateFence)(device_, &fence, nullptr, &fence_) != VK_SUCCESS) {
      return false;
    }
    VkQueue queue;
    PROC(vkGetDeviceQueue)(device_, 0, 0, &queue);
    const uint64_t value = 1;
    VkTimelineSemaphoreSubmitInfo timeline = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &value};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                           .pNext = &timeline,
                           .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &gate_,
                           .pWaitDstStageMask = &stage};
    VkFenceGetFdInfoKHR export_info = {
        .sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
        .fence = fence_,
        .handleType = handle_type};
    return PROC(vkQueueSubmit)(queue, 1, &submit, fence_) == VK_SUCCESS &&
           export_fd(device_, &export_info, &fd_) == VK_SUCCESS && fd_ >= 0;
#undef PROC
  }

  bool Signal() {
    if (!gate_ || signaled_) {
      return false;
    }
    VkSemaphoreSignalInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = gate_,
        .value = 1};
    signaled_ = signal_(device_, &signal) == VK_SUCCESS;
    return signaled_;
  }

  int TakeFD() { return std::exchange(fd_, -1); }

 private:
  void* lib_ = nullptr;
  VkInstance instance_ = nullptr;
  VkDevice device_ = nullptr;
  VkSemaphore gate_ = nullptr;
  VkFence fence_ = nullptr;
  PFN_vkDestroyInstance destroy_instance_ = nullptr;
  PFN_vkDestroyDevice destroy_device_ = nullptr;
  PFN_vkDeviceWaitIdle wait_idle_ = nullptr;
  PFN_vkDestroySemaphore destroy_semaphore_ = nullptr;
  PFN_vkDestroyFence destroy_fence_ = nullptr;
  PFN_vkSignalSemaphore signal_ = nullptr;
  int fd_ = -1;
  bool signaled_ = false;
};

}  // namespace video_test
#else
namespace video_test {
class TestFence {
 public:
  bool Create() { return false; }
  int TakeFD() { return -1; }
  bool Signal() { return false; }
};
}  // namespace video_test
#endif

#endif  // CEF_TESTS_CEFTESTS_VIDEO_TEST_FENCE_LINUX_H_
