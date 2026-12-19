// SPDX-License-Identifier: GPL-3.0-or-later

// Immersive OpenXR + Vulkan VR host for Quest 3:
// - Initializes OpenXR 1.1 with XR_KHR_vulkan_enable2 and optional XR_FB_passthrough.
// - Creates a high-resolution hardware-timewarped XrCompositionLayerQuad floating in 3D space.
// - Listens on abstract Unix socket @idroid-display (kernel/display_link.h) to receive
//   zero-copy AHardwareBuffer frames from gpu-host, imports them into Vulkan via
//   VK_ANDROID_external_memory_android_hardware_buffer, and blits them into the quad swapchain.

#define XR_USE_PLATFORM_ANDROID 1
#define XR_USE_GRAPHICS_API_VULKAN 1
#define VK_USE_PLATFORM_ANDROID_KHR 1

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <errno.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "../../kernel/display_link.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "VisionDroidVR", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "VisionDroidVR", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "VisionDroidVR", __VA_ARGS__)

namespace {

constexpr uint32_t kQuadWidth = 1920;
constexpr uint32_t kQuadHeight = 1440;
constexpr int kMaxBuffers = 16;

struct ImportedBuffer {
  uint64_t id = 0;
  AHardwareBuffer* ahb = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct DisplayState {
  std::mutex mu;
  int listen_fd = -1;
  int client_fd = -1;
  ImportedBuffer buffers[kMaxBuffers];
  int latest_idx = -1;
  uint32_t latest_seq = 0;
  uint64_t frame_count = 0;
  int latest_acquire_fence = -1;
  bool dirty = false;
};

JavaVM* g_vm = nullptr;
jobject g_activity = nullptr;
std::atomic<bool> g_running{false};
pthread_t g_xr_thread{};
pthread_t g_disp_thread{};
bool g_xr_thread_started = false;
bool g_disp_thread_started = false;
DisplayState g_disp;

// Vulkan handles owned by the XR thread (also used to destroy imported AHB images on shutdown).
VkInstance g_vk_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_vk_phys = VK_NULL_HANDLE;
VkDevice g_vk_device = VK_NULL_HANDLE;
uint32_t g_vk_queue_family = 0;
VkQueue g_vk_queue = VK_NULL_HANDLE;
VkCommandPool g_vk_cmd_pool = VK_NULL_HANDLE;
VkCommandBuffer g_vk_cmd = VK_NULL_HANDLE;
VkFence g_vk_fence = VK_NULL_HANDLE;
PFN_vkGetAndroidHardwareBufferPropertiesANDROID g_pfn_get_ahb_props = nullptr;

bool check_xr(XrResult r, const char* what) {
  if (XR_SUCCEEDED(r)) return true;
  LOGE("OpenXR %s failed: %d", what, static_cast<int>(r));
  return false;
}

bool check_vk(VkResult r, const char* what) {
  if (r == VK_SUCCESS) return true;
  LOGE("Vulkan %s failed: %d", what, static_cast<int>(r));
  return false;
}

void destroy_imported_vk(ImportedBuffer& b) {
  if (g_vk_device != VK_NULL_HANDLE) {
    if (b.image != VK_NULL_HANDLE) {
      vkDestroyImage(g_vk_device, b.image, nullptr);
      b.image = VK_NULL_HANDLE;
    }
    if (b.memory != VK_NULL_HANDLE) {
      vkFreeMemory(g_vk_device, b.memory, nullptr);
      b.memory = VK_NULL_HANDLE;
    }
  }
}

void release_buffer_slot(ImportedBuffer& b) {
  destroy_imported_vk(b);
  if (b.ahb) {
    AHardwareBuffer_release(b.ahb);
    b.ahb = nullptr;
  }
  b.id = 0;
  b.width = 0;
  b.height = 0;
}

uint32_t find_memory_type(uint32_t type_bits) {
  VkPhysicalDeviceMemoryProperties props{};
  vkGetPhysicalDeviceMemoryProperties(g_vk_phys, &props);
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    if (type_bits & (1u << i)) return i;
  }
  return 0;
}

bool ensure_imported_vk(ImportedBuffer& b) {
  if (b.image != VK_NULL_HANDLE) return true;
  if (!b.ahb || !g_pfn_get_ahb_props || g_vk_device == VK_NULL_HANDLE) return false;

  VkAndroidHardwareBufferFormatPropertiesANDROID fmt_props{
      VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
  VkAndroidHardwareBufferPropertiesANDROID ahb_props{
      VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, &fmt_props};
  if (!check_vk(g_pfn_get_ahb_props(g_vk_device, b.ahb, &ahb_props), "getAHBProps")) return false;

  VkFormat format = fmt_props.format != VK_FORMAT_UNDEFINED ? fmt_props.format : VK_FORMAT_R8G8B8A8_UNORM;

  VkExternalMemoryImageCreateInfo ext_img{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  ext_img.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext_img};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = format;
  ici.extent = {b.width, b.height, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  if (!check_vk(vkCreateImage(g_vk_device, &ici, nullptr, &b.image), "vkCreateImage(AHB)")) return false;

  VkImportAndroidHardwareBufferInfoANDROID import_info{
      VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
  import_info.buffer = b.ahb;

  VkMemoryDedicatedAllocateInfo ded_info{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &import_info};
  ded_info.image = b.image;

  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded_info};
  mai.allocationSize = ahb_props.allocationSize;
  mai.memoryTypeIndex = find_memory_type(ahb_props.memoryTypeBits);

  if (!check_vk(vkAllocateMemory(g_vk_device, &mai, nullptr, &b.memory), "vkAllocateMemory(AHB)")) {
    vkDestroyImage(g_vk_device, b.image, nullptr);
    b.image = VK_NULL_HANDLE;
    return false;
  }
  if (!check_vk(vkBindImageMemory(g_vk_device, b.image, b.memory, 0), "vkBindImageMemory(AHB)")) {
    destroy_imported_vk(b);
    return false;
  }
  LOGI("Imported AHB id=%llu (%ux%u fmt=%d)", (unsigned long long)b.id, b.width, b.height, format);
  return true;
}

void send_released_ack(int fd, uint32_t seq) {
  if (fd < 0) return;
  DisplayPacket p{kDisplayReleased, seq, 0, 0, 0};
  send(fd, &p, sizeof(p), MSG_NOSIGNAL | MSG_DONTWAIT);
}

void send_showing_msg(int fd, uint32_t showing) {
  if (fd < 0) return;
  DisplayPacket p{kDisplayShowing, showing, 0, kDisplayVersion, 0};
  send(fd, &p, sizeof(p), MSG_NOSIGNAL | MSG_DONTWAIT);
}

int recv_packet(int fd, DisplayPacket* p, int* out_fence) {
  *out_fence = -1;
  struct iovec iov = {p, sizeof(*p)};
  alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  struct msghdr msg = {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);
  ssize_t n;
  do {
    n = recvmsg(fd, &msg, 0);
  } while (n < 0 && errno == EINTR);
  if (n != static_cast<ssize_t>(sizeof(*p))) return -1;
  for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      memcpy(out_fence, CMSG_DATA(c), sizeof(int));
    }
  }
  return 0;
}

void* display_link_thread(void*) {
  int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (srv < 0) {
    LOGE("display socket failed: %s", strerror(errno));
    return nullptr;
  }
  struct sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  const size_t nlen = strlen(IDROID_DISPLAY_LINK_NAME);
  addr.sun_path[0] = '\0';
  memcpy(addr.sun_path + 1, IDROID_DISPLAY_LINK_NAME, nlen);
  const socklen_t alen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
  if (bind(srv, reinterpret_cast<struct sockaddr*>(&addr), alen) != 0 || listen(srv, 4) != 0) {
    LOGW("display bind(@%s) failed: %s", IDROID_DISPLAY_LINK_NAME, strerror(errno));
    close(srv);
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lk(g_disp.mu);
    g_disp.listen_fd = srv;
  }
  LOGI("Listening on @%s for zero-copy AHardwareBuffer frames", IDROID_DISPLAY_LINK_NAME);

  while (g_running.load()) {
    struct pollfd pfd = {srv, POLLIN, 0};
    int pr = poll(&pfd, 1, 200);
    if (pr <= 0) continue;
    int cli = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
    if (cli < 0) continue;
    LOGI("Display link client connected (fd=%d)", cli);
    {
      std::lock_guard<std::mutex> lk(g_disp.mu);
      g_disp.client_fd = cli;
    }
    send_showing_msg(cli, 1);

    while (g_running.load()) {
      struct pollfd cpfd = {cli, POLLIN, 0};
      int cpr = poll(&cpfd, 1, 200);
      if (cpr == 0) continue;
      if (cpr < 0) break;
      DisplayPacket pkt{};
      int fence = -1;
      if (recv_packet(cli, &pkt, &fence) != 0) break;

      if (pkt.magic == kDisplayBuffer) {
        if (fence >= 0) close(fence);
        AHardwareBuffer* ahb = nullptr;
        if (AHardwareBuffer_recvHandleFromUnixSocket(cli, &ahb) != 0 || !ahb) {
          LOGW("AHardwareBuffer_recvHandleFromUnixSocket failed");
          break;
        }
        uint64_t id = static_cast<uint64_t>(pkt.a) | (static_cast<uint64_t>(pkt.b) << 32);
        std::lock_guard<std::mutex> lk(g_disp.mu);
        int slot = -1;
        for (int i = 0; i < kMaxBuffers; ++i) {
          if (g_disp.buffers[i].id == id || !g_disp.buffers[i].ahb) {
            slot = i;
            if (g_disp.buffers[i].id == id) break;
          }
        }
        if (slot < 0) slot = 0;
        release_buffer_slot(g_disp.buffers[slot]);
        g_disp.buffers[slot].id = id;
        g_disp.buffers[slot].ahb = ahb;
        g_disp.buffers[slot].width = pkt.c;
        g_disp.buffers[slot].height = pkt.d;
        LOGI("Registered display buffer slot=%d id=%llu (%ux%u)", slot, (unsigned long long)id, pkt.c, pkt.d);
      } else if (pkt.magic == kDisplayFrame) {
        uint64_t id = static_cast<uint64_t>(pkt.a) | (static_cast<uint64_t>(pkt.b) << 32);
        uint32_t seq = pkt.c;
        if (id == 0) {
          if (fence >= 0) close(fence);
          send_released_ack(cli, seq);
          continue;
        }
        uint32_t old_seq = 0;
        bool had_old = false;
        {
          std::lock_guard<std::mutex> lk(g_disp.mu);
          int found = -1;
          for (int i = 0; i < kMaxBuffers; ++i) {
            if (g_disp.buffers[i].ahb && g_disp.buffers[i].id == id) {
              found = i;
              break;
            }
          }
          if (found >= 0) {
            if (g_disp.latest_idx >= 0) {
              old_seq = g_disp.latest_seq;
              had_old = true;
            }
            if (g_disp.latest_acquire_fence >= 0) close(g_disp.latest_acquire_fence);
            g_disp.latest_idx = found;
            g_disp.latest_seq = seq;
            g_disp.latest_acquire_fence = fence;
            g_disp.frame_count++;
            g_disp.dirty = true;
          } else {
            if (fence >= 0) close(fence);
            send_released_ack(cli, seq);
          }
        }
        if (had_old) send_released_ack(cli, old_seq);
      } else {
        if (fence >= 0) close(fence);
      }
    }

    LOGI("Display link client disconnected");
    {
      std::lock_guard<std::mutex> lk(g_disp.mu);
      if (g_disp.latest_acquire_fence >= 0) {
        close(g_disp.latest_acquire_fence);
        g_disp.latest_acquire_fence = -1;
      }
      g_disp.latest_idx = -1;
      g_disp.client_fd = -1;
      for (int i = 0; i < kMaxBuffers; ++i) release_buffer_slot(g_disp.buffers[i]);
    }
    close(cli);
  }
  close(srv);
  return nullptr;
}

void transition_image(VkCommandBuffer cmd, VkImage img, VkImageLayout old_l, VkImageLayout new_l,
                      VkAccessFlags src_acc, VkAccessFlags dst_acc, VkPipelineStageFlags src_st,
                      VkPipelineStageFlags dst_st) {
  VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  bar.oldLayout = old_l;
  bar.newLayout = new_l;
  bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bar.image = img;
  bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  bar.srcAccessMask = src_acc;
  bar.dstAccessMask = dst_acc;
  vkCmdPipelineBarrier(cmd, src_st, dst_st, 0, 0, nullptr, 0, nullptr, 1, &bar);
}

void render_quad_frame(VkImage dst_image, uint32_t dst_w, uint32_t dst_h, uint64_t tick) {
  vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
  vkResetFences(g_vk_device, 1, &g_vk_fence);
  vkResetCommandBuffer(g_vk_cmd, 0);

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(g_vk_cmd, &bi);

  transition_image(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT);

  bool blitted = false;
  {
    std::lock_guard<std::mutex> lk(g_disp.mu);
    if (g_disp.latest_idx >= 0) {
      ImportedBuffer& src = g_disp.buffers[g_disp.latest_idx];
      if (g_disp.latest_acquire_fence >= 0) {
        struct pollfd fp = {g_disp.latest_acquire_fence, POLLIN, 0};
        poll(&fp, 1, 50);
        close(g_disp.latest_acquire_fence);
        g_disp.latest_acquire_fence = -1;
      }
      if (ensure_imported_vk(src) && src.image != VK_NULL_HANDLE) {
        transition_image(g_vk_cmd, src.image, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {static_cast<int32_t>(src.width), static_cast<int32_t>(src.height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h), 1};
        vkCmdBlitImage(g_vk_cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        blitted = true;
      }
    }
  }

  if (!blitted) {
    // Sleek breathing frosted-glass spatial placeholder while waiting for visionOS frames.
    float pulse = 0.5f + 0.5f * sinf(static_cast<float>(tick) * 0.03f);
    VkClearColorValue cc{};
    cc.float32[0] = 0.08f + 0.04f * pulse;
    cc.float32[1] = 0.14f + 0.06f * pulse;
    cc.float32[2] = 0.24f + 0.08f * pulse;
    cc.float32[3] = 0.88f;
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &range);
  }

  transition_image(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

  vkEndCommandBuffer(g_vk_cmd);

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &g_vk_cmd;
  vkQueueSubmit(g_vk_queue, 1, &si, g_vk_fence);
  vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
}

void* xr_main_thread(void*) {
  JNIEnv* env = nullptr;
  if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
    LOGE("AttachCurrentThread failed");
    return nullptr;
  }

  // 1. Initialize Android OpenXR loader
  PFN_xrInitializeLoaderKHR pfn_init_loader = nullptr;
  if (XR_SUCCEEDED(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                         reinterpret_cast<PFN_xrVoidFunction*>(&pfn_init_loader))) &&
      pfn_init_loader) {
    XrLoaderInitInfoAndroidKHR init_info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    init_info.applicationVM = g_vm;
    init_info.applicationContext = g_activity;
    check_xr(pfn_init_loader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&init_info)),
             "xrInitializeLoaderKHR");
  }

  // 2. Query available OpenXR extensions
  uint32_t ext_count = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
  std::vector<XrExtensionProperties> exts(ext_count, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, exts.data());
  auto has_ext = [&](const char* name) {
    for (const auto& e : exts)
      if (strcmp(e.extensionName, name) == 0) return true;
    return false;
  };

  std::vector<const char*> enabled_exts;
  enabled_exts.push_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
  enabled_exts.push_back(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
  const bool want_passthrough = has_ext(XR_FB_PASSTHROUGH_EXTENSION_NAME);
  if (want_passthrough) enabled_exts.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
  LOGI("OpenXR extensions: total=%u, passthrough=%d", ext_count, want_passthrough ? 1 : 0);

  XrInstanceCreateInfoAndroidKHR android_ci{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  android_ci.applicationVM = g_vm;
  android_ci.applicationActivity = g_activity;

  XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO, &android_ci};
  snprintf(ici.applicationInfo.applicationName, sizeof(ici.applicationInfo.applicationName), "VisionDroidVR");
  ici.applicationInfo.applicationVersion = 1;
  snprintf(ici.applicationInfo.engineName, sizeof(ici.applicationInfo.engineName), "iDroidXR");
  ici.applicationInfo.engineVersion = 1;
  ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  ici.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
  ici.enabledExtensionNames = enabled_exts.data();

  XrInstance instance = XR_NULL_HANDLE;
  if (!check_xr(xrCreateInstance(&ici, &instance), "xrCreateInstance")) {
    g_vm->DetachCurrentThread();
    return nullptr;
  }

  XrSystemGetInfo sys_info{XR_TYPE_SYSTEM_GET_INFO};
  sys_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XrSystemId sys_id = XR_NULL_SYSTEM_ID;
  if (!check_xr(xrGetSystem(instance, &sys_info, &sys_id), "xrGetSystem")) {
    xrDestroyInstance(instance);
    g_vm->DetachCurrentThread();
    return nullptr;
  }

  XrSystemProperties sys_props{XR_TYPE_SYSTEM_PROPERTIES};
  xrGetSystemProperties(instance, sys_id, &sys_props);
  LOGI("OpenXR System: %s (vendor=%u)", sys_props.systemName, sys_props.vendorId);

  // 3. Create Vulkan instance & device via XR_KHR_vulkan_enable2
  PFN_xrGetVulkanGraphicsRequirements2KHR pfn_get_reqs = nullptr;
  PFN_xrCreateVulkanInstanceKHR pfn_create_vk_inst = nullptr;
  PFN_xrGetVulkanGraphicsDevice2KHR pfn_get_vk_phys = nullptr;
  PFN_xrCreateVulkanDeviceKHR pfn_create_vk_dev = nullptr;
  xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsRequirements2KHR",
                        reinterpret_cast<PFN_xrVoidFunction*>(&pfn_get_reqs));
  xrGetInstanceProcAddr(instance, "xrCreateVulkanInstanceKHR",
                        reinterpret_cast<PFN_xrVoidFunction*>(&pfn_create_vk_inst));
  xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsDevice2KHR",
                        reinterpret_cast<PFN_xrVoidFunction*>(&pfn_get_vk_phys));
  xrGetInstanceProcAddr(instance, "xrCreateVulkanDeviceKHR",
                        reinterpret_cast<PFN_xrVoidFunction*>(&pfn_create_vk_dev));

  XrGraphicsRequirementsVulkan2KHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
  pfn_get_reqs(instance, sys_id, &reqs);

  VkApplicationInfo vk_app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  vk_app.pApplicationName = "VisionDroidVR";
  vk_app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo vk_ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  vk_ici.pApplicationInfo = &vk_app;

  XrVulkanInstanceCreateInfoKHR xr_vk_ici{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
  xr_vk_ici.systemId = sys_id;
  xr_vk_ici.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
  xr_vk_ici.vulkanCreateInfo = &vk_ici;
  VkResult vk_res = VK_SUCCESS;
  if (!check_xr(pfn_create_vk_inst(instance, &xr_vk_ici, &g_vk_instance, &vk_res),
                "xrCreateVulkanInstanceKHR") ||
      !check_vk(vk_res, "vkCreateInstance")) {
    xrDestroyInstance(instance);
    g_vm->DetachCurrentThread();
    return nullptr;
  }

  XrVulkanGraphicsDeviceGetInfoKHR gd_info{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
  gd_info.systemId = sys_id;
  gd_info.vulkanInstance = g_vk_instance;
  pfn_get_vk_phys(instance, &gd_info, &g_vk_phys);

  uint32_t qcount = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys, &qcount, nullptr);
  std::vector<VkQueueFamilyProperties> qprops(qcount);
  vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys, &qcount, qprops.data());
  for (uint32_t i = 0; i < qcount; ++i) {
    if (qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
      g_vk_queue_family = i;
      break;
    }
  }

  float qprio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = g_vk_queue_family;
  qci.queueCount = 1;
  qci.pQueuePriorities = &qprio;

  const char* dev_exts[] = {
      VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
      VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
      VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
      VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
      VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
      VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
      VK_KHR_MAINTENANCE1_EXTENSION_NAME,
  };
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = sizeof(dev_exts) / sizeof(dev_exts[0]);
  dci.ppEnabledExtensionNames = dev_exts;

  XrVulkanDeviceCreateInfoKHR xr_dci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
  xr_dci.systemId = sys_id;
  xr_dci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
  xr_dci.vulkanPhysicalDevice = g_vk_phys;
  xr_dci.vulkanCreateInfo = &dci;
  if (!check_xr(pfn_create_vk_dev(instance, &xr_dci, &g_vk_device, &vk_res), "xrCreateVulkanDeviceKHR") ||
      !check_vk(vk_res, "vkCreateDevice")) {
    xrDestroyInstance(instance);
    g_vm->DetachCurrentThread();
    return nullptr;
  }
  vkGetDeviceQueue(g_vk_device, g_vk_queue_family, 0, &g_vk_queue);
  g_pfn_get_ahb_props = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
      vkGetDeviceProcAddr(g_vk_device, "vkGetAndroidHardwareBufferPropertiesANDROID"));

  VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cpci.queueFamilyIndex = g_vk_queue_family;
  vkCreateCommandPool(g_vk_device, &cpci, nullptr, &g_vk_cmd_pool);
  VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cbai.commandPool = g_vk_cmd_pool;
  cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cbai.commandBufferCount = 1;
  vkAllocateCommandBuffers(g_vk_device, &cbai, &g_vk_cmd);
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  vkCreateFence(g_vk_device, &fci, nullptr, &g_vk_fence);

  // 4. Create XrSession + LOCAL space
  XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
  binding.instance = g_vk_instance;
  binding.physicalDevice = g_vk_phys;
  binding.device = g_vk_device;
  binding.queueFamilyIndex = g_vk_queue_family;
  binding.queueIndex = 0;

  XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, &binding};
  sci.systemId = sys_id;
  XrSession session = XR_NULL_HANDLE;
  if (!check_xr(xrCreateSession(instance, &sci, &session), "xrCreateSession")) {
    xrDestroyInstance(instance);
    g_vm->DetachCurrentThread();
    return nullptr;
  }

  XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  rsci.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};
  XrSpace local_space = XR_NULL_HANDLE;
  check_xr(xrCreateReferenceSpace(session, &rsci, &local_space), "xrCreateReferenceSpace");

  // 5. Optional Quest 3 Color Passthrough (XR_FB_passthrough)
  XrPassthroughFB passthrough = XR_NULL_HANDLE;
  XrPassthroughLayerFB pt_layer = XR_NULL_HANDLE;
  if (want_passthrough) {
    PFN_xrCreatePassthroughFB pfn_create_pt = nullptr;
    PFN_xrPassthroughStartFB pfn_start_pt = nullptr;
    PFN_xrCreatePassthroughLayerFB pfn_create_pt_layer = nullptr;
    PFN_xrPassthroughLayerResumeFB pfn_resume_pt_layer = nullptr;
    xrGetInstanceProcAddr(instance, "xrCreatePassthroughFB", reinterpret_cast<PFN_xrVoidFunction*>(&pfn_create_pt));
    xrGetInstanceProcAddr(instance, "xrPassthroughStartFB", reinterpret_cast<PFN_xrVoidFunction*>(&pfn_start_pt));
    xrGetInstanceProcAddr(instance, "xrCreatePassthroughLayerFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_create_pt_layer));
    xrGetInstanceProcAddr(instance, "xrPassthroughLayerResumeFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_resume_pt_layer));
    if (pfn_create_pt && pfn_start_pt && pfn_create_pt_layer && pfn_resume_pt_layer) {
      XrPassthroughCreateInfoFB ptci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
      if (XR_SUCCEEDED(pfn_create_pt(session, &ptci, &passthrough))) {
        pfn_start_pt(passthrough);
        XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
        lci.passthrough = passthrough;
        lci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
        lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
        if (XR_SUCCEEDED(pfn_create_pt_layer(session, &lci, &pt_layer))) {
          pfn_resume_pt_layer(pt_layer);
          LOGI("Quest 3 Passthrough active!");
        }
      }
    }
  }

  // 6. Create high-res floating spatial window Quad Swapchain
  uint32_t fmt_count = 0;
  xrEnumerateSwapchainFormats(session, 0, &fmt_count, nullptr);
  std::vector<int64_t> fmts(fmt_count);
  xrEnumerateSwapchainFormats(session, fmt_count, &fmt_count, fmts.data());
  int64_t chosen_fmt = VK_FORMAT_R8G8B8A8_SRGB;
  bool found_fmt = false;
  for (int64_t f : fmts) {
    if (f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_R8G8B8A8_UNORM) {
      chosen_fmt = f;
      found_fmt = true;
      break;
    }
  }
  if (!found_fmt && !fmts.empty()) chosen_fmt = fmts[0];

  XrSwapchainCreateInfo swci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  swci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
  swci.format = chosen_fmt;
  swci.sampleCount = 1;
  swci.width = kQuadWidth;
  swci.height = kQuadHeight;
  swci.faceCount = 1;
  swci.arraySize = 1;
  swci.mipCount = 1;
  XrSwapchain quad_swapchain = XR_NULL_HANDLE;
  if (!check_xr(xrCreateSwapchain(session, &swci, &quad_swapchain), "xrCreateSwapchain")) {
    xrDestroySession(session);
    xrDestroyInstance(instance);
    g_vm->DetachCurrentThread();
    return nullptr;
  }

  uint32_t img_count = 0;
  xrEnumerateSwapchainImages(quad_swapchain, 0, &img_count, nullptr);
  std::vector<XrSwapchainImageVulkan2KHR> sw_imgs(img_count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  xrEnumerateSwapchainImages(quad_swapchain, img_count, &img_count,
                             reinterpret_cast<XrSwapchainImageBaseHeader*>(sw_imgs.data()));
  LOGI("OpenXR Quad Swapchain ready: %ux%u fmt=%lld images=%u", kQuadWidth, kQuadHeight, (long long)chosen_fmt,
       img_count);

  // 7. Main OpenXR frame loop
  bool session_running = false;
  uint64_t tick = 0;
  while (g_running.load()) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance, &ev) == XR_SUCCESS) {
      if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
        LOGI("XrSession state -> %d", static_cast<int>(sc->state));
        if (sc->state == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo sbi{XR_TYPE_SESSION_BEGIN_INFO};
          sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          if (check_xr(xrBeginSession(session, &sbi), "xrBeginSession")) session_running = true;
        } else if (sc->state == XR_SESSION_STATE_STOPPING) {
          xrEndSession(session);
          session_running = false;
        } else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING) {
          g_running.store(false);
        }
      }
      ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }

    if (!session_running) {
      usleep(20000);
      continue;
    }

    XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (!check_xr(xrWaitFrame(session, &fwi, &fs), "xrWaitFrame")) break;

    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
    if (!check_xr(xrBeginFrame(session, &fbi), "xrBeginFrame")) break;

    std::vector<const XrCompositionLayerBaseHeader*> layers;
    XrCompositionLayerPassthroughFB pt_comp{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
    if (pt_layer != XR_NULL_HANDLE) {
      pt_comp.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      pt_comp.layerHandle = pt_layer;
      layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&pt_comp));
    }

    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    if (fs.shouldRender) {
      uint32_t idx = 0;
      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      if (XR_SUCCEEDED(xrAcquireSwapchainImage(quad_swapchain, &ai, &idx))) {
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        if (XR_SUCCEEDED(xrWaitSwapchainImage(quad_swapchain, &wi))) {
          render_quad_frame(sw_imgs[idx].image, kQuadWidth, kQuadHeight, tick++);
        }
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(quad_swapchain, &ri);

        quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        quad.space = local_space;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = quad_swapchain;
        quad.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kQuadWidth), static_cast<int32_t>(kQuadHeight)}};
        quad.subImage.imageArrayIndex = 0;
        quad.pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.6f}};
        quad.size = {1.6f, 1.2f};
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
      }
    }

    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode =
        pt_layer != XR_NULL_HANDLE ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = static_cast<uint32_t>(layers.size());
    fei.layers = layers.data();
    xrEndFrame(session, &fei);
  }

  // Cleanup
  {
    std::lock_guard<std::mutex> lk(g_disp.mu);
    for (int i = 0; i < kMaxBuffers; ++i) destroy_imported_vk(g_disp.buffers[i]);
  }
  xrDestroySwapchain(quad_swapchain);
  xrDestroySpace(local_space);
  xrDestroySession(session);
  xrDestroyInstance(instance);
  g_vm->DetachCurrentThread();
  LOGI("OpenXR main thread exited cleanly");
  return nullptr;
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
  g_vm = vm;
  return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL Java_dev_visiondroid_vr_VrActivity_nativeStart(JNIEnv* env, jclass,
                                                                               jobject activity) {
  if (g_running.exchange(true)) return;
  g_activity = env->NewGlobalRef(activity);
  g_disp_thread_started = pthread_create(&g_disp_thread, nullptr, display_link_thread, nullptr) == 0;
  g_xr_thread_started = pthread_create(&g_xr_thread, nullptr, xr_main_thread, nullptr) == 0;
}

extern "C" JNIEXPORT void JNICALL Java_dev_visiondroid_vr_VrActivity_nativeStop(JNIEnv* env, jclass) {
  if (!g_running.exchange(false)) return;
  if (g_xr_thread_started) {
    pthread_join(g_xr_thread, nullptr);
    g_xr_thread_started = false;
  }
  if (g_disp_thread_started) {
    pthread_join(g_disp_thread, nullptr);
    g_disp_thread_started = false;
  }
  if (g_activity) {
    env->DeleteGlobalRef(g_activity);
    g_activity = nullptr;
  }
}
