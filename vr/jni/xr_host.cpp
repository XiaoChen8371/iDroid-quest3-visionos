// SPDX-License-Identifier: GPL-3.0-or-later

// Immersive OpenXR + Vulkan VR host for Quest 3:
// - Initializes OpenXR 1.1 with XR_KHR_vulkan_enable2 and optional XR_FB_passthrough.
// - Projects one guest image into both eyes, with cylinder and quad fallbacks.
// - Listens on abstract Unix socket @idroid-display (kernel/display_link.h) to receive
//   zero-copy AHardwareBuffer frames from gpu-host, imports them into Vulkan via
//   VK_ANDROID_external_memory_android_hardware_buffer, and blits them into the quad swapchain.

#define XR_USE_PLATFORM_ANDROID 1
#define XR_USE_GRAPHICS_API_VULKAN 1
#define VK_USE_PLATFORM_ANDROID_KHR 1

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "../../kernel/display_link.h"
#include "boot_state.h"
#include "handle_target.h"
#include <chrono>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "VisionDroidVR", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "VisionDroidVR", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "VisionDroidVR", __VA_ARGS__)

namespace {

constexpr uint32_t kQuadWidth = 1600;
constexpr uint32_t kQuadHeight = 1440;
constexpr float kQuadAspect = static_cast<float>(kQuadWidth) / static_cast<float>(kQuadHeight);
constexpr int32_t kSplashOffsetX = static_cast<int32_t>((kQuadWidth - idroid_vr::kSplashWidth) / 2);
constexpr int32_t kSplashOffsetY = static_cast<int32_t>((kQuadHeight - idroid_vr::kSplashHeight) / 2);
constexpr int kMaxBuffers = 64;

int64_t monotonic_ns() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int64_t monotonic_ms() {
  return monotonic_ns() / 1000000LL;
}

// Persistent non-blocking TCP input link to ikernel's panel port (127.0.0.1:27194).
// Sends IDNP immediately upon connect so ikernel never wastes CPU/TCP sending 11 MB RGBA
// frames, and streams timestamped (IDTM + IDTC) down/move/up events for low-latency taps
// and smooth continuous drag/swipe gestures.
class PanelInputClient {
 public:
  enum class Kind { TouchDown, TouchMove, TouchUp, TouchCancel, HomeKey };
  struct Event {
    Kind kind;
    uint32_t finger = 0;
    float u = 0.0f;
    float v = 0.0f;
    int64_t time_ns = 0;
    bool was_drag = false;
    int64_t release_at_ns = 0;
  };

  void start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) return;
    running_ = true;
    worker_ = std::thread([this] { run(); });
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!running_) return;
      running_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
  }

  ~PanelInputClient() { stop(); }

  void push_touch(const idroid_vr::TouchEvent& ev, bool place_window = false) {
    if (ev.action == idroid_vr::TouchAction::None) return;
    Event item{};
    item.finger = std::min<uint32_t>(ev.finger, 4u);
    item.u = std::clamp(ev.u, 0.0f, 1.0f);
    item.v = std::clamp(ev.v, 0.0f, 1.0f);
    item.time_ns = monotonic_ns();
    item.was_drag = ev.was_drag;
    if (place_window && ev.was_drag && ev.action == idroid_vr::TouchAction::Up)
      item.release_at_ns = item.time_ns + 140000000LL;
    switch (ev.action) {
      case idroid_vr::TouchAction::Down: item.kind = Kind::TouchDown; break;
      case idroid_vr::TouchAction::Move: item.kind = Kind::TouchMove; break;
      case idroid_vr::TouchAction::Up: item.kind = Kind::TouchUp; break;
      case idroid_vr::TouchAction::Cancel: item.kind = Kind::TouchCancel; break;
      default: return;
    }
    enqueue(item);
  }

  void push_home() {
    Event item{};
    item.kind = Kind::HomeKey;
    item.time_ns = monotonic_ns();
    enqueue(item);
  }

  void push_head_pose(float px, float py, float pz,
                      float qx, float qy, float qz, float qw,
                      uint32_t flags = 1) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_) return;
    pending_pos_[0] = px;
    pending_pos_[1] = py;
    pending_pos_[2] = pz;
    pending_quat_[0] = qx;
    pending_quat_[1] = qy;
    pending_quat_[2] = qz;
    pending_quat_[3] = qw;
    pending_flags_ = flags;
    has_pending_pose_ = true;
    cv_.notify_one();
  }

  void push_gaze_pose(float px, float py, float pz,
                      float qx, float qy, float qz, float qw) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_) return;
    pending_gaze_pos_[0] = px;
    pending_gaze_pos_[1] = py;
    pending_gaze_pos_[2] = pz;
    pending_gaze_quat_[0] = qx;
    pending_gaze_quat_[1] = qy;
    pending_gaze_quat_[2] = qz;
    pending_gaze_quat_[3] = qw;
    has_pending_gaze_ = true;
    cv_.notify_one();
  }

  uint64_t pose_sent_count() const {
    return pose_sent_count_.load(std::memory_order_relaxed);
  }

  uint64_t gaze_sent_count() const {
    return gaze_sent_count_.load(std::memory_order_relaxed);
  }

 private:
  static constexpr uint32_t kTouchMagic = 0x43544449;       // 'IDTC'
  static constexpr uint32_t kKeyMagic = 0x594b4449;         // 'IDKY'
  static constexpr uint32_t kTimeMagic = 0x4d544449;        // 'IDTM'
  static constexpr uint32_t kNoPicturesMagic = 0x504e4449;  // 'IDNP'
  static constexpr uint32_t kHeadPoseMagic = 0x50484449;    // 'IDHP'

  void enqueue(const Event& item) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_) return;
    // Coalesce consecutive TouchMove events for the same finger if busy, never dropping edges.
    if (item.kind == Kind::TouchMove && !queue_.empty() &&
        queue_.back().kind == Kind::TouchMove && queue_.back().finger == item.finger) {
      queue_.back() = item;
    } else {
      if (queue_.size() > 64 && item.kind == Kind::TouchMove) return;
      queue_.push_back(item);
    }
    cv_.notify_one();
  }

  void close_sock() {
    if (sock_ >= 0) {
      close(sock_);
      sock_ = -1;
    }
  }

  bool send_all(const void* data, size_t len) {
    if (sock_ < 0) return false;
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    while (len > 0) {
      ssize_t n = send(sock_, ptr, len, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd p{sock_, POLLOUT, 0};
        if (poll(&p, 1, 200) <= 0) return false;
        continue;
      }
      if (n <= 0) return false;
      ptr += n;
      len -= static_cast<size_t>(n);
    }
    return true;
  }

  void drain_incoming() {
    if (sock_ < 0) return;
    uint8_t trash[512];
    for (int i = 0; i < 8; ++i) {
      ssize_t n = recv(sock_, trash, sizeof(trash), MSG_DONTWAIT);
      if (n > 0) continue;
      if (n == 0) {
        close_sock();
      }
      break;
    }
  }

  bool ensure_connected() {
    if (sock_ >= 0) {
      drain_incoming();
      if (sock_ >= 0) return true;
    }
    const int64_t now = monotonic_ms();
    if (last_connect_fail_ms_ > 0 && (now - last_connect_fail_ms_) < 120) {
      return false;
    }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
      last_connect_fail_ms_ = now;
      return false;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(27194);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int cr = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (cr != 0 && errno != EINPROGRESS) {
      close(fd);
      last_connect_fail_ms_ = now;
      return false;
    }
    if (cr != 0) {
      pollfd p{fd, POLLOUT, 0};
      if (poll(&p, 1, 200) <= 0) {
        close(fd);
        last_connect_fail_ms_ = now;
        return false;
      }
      int so_err = 0;
      socklen_t slen = sizeof(so_err);
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
        close(fd);
        last_connect_fail_ms_ = now;
        return false;
      }
    }
    sock_ = fd;
    last_connect_fail_ms_ = 0;
    // Suppress 11 MB raw RGBA frames on this input-only TCP connection.
    uint32_t no_pic[5] = {kNoPicturesMagic, 1, 0, 0, 0};
    if (!send_all(no_pic, sizeof(no_pic))) {
      close_sock();
      last_connect_fail_ms_ = now;
      return false;
    }
    LOGI("Persistent panel input link connected (IDNP + IDHP 6DoF enabled)");
    return true;
  }

  bool send_head_pose_packet(const float pos[3], const float quat[4], uint32_t flags) {
    uint32_t pkt[9]{};
    pkt[0] = kHeadPoseMagic;
    pkt[1] = flags;
    memcpy(&pkt[2], pos, 3 * sizeof(float));
    memcpy(&pkt[5], quat, 4 * sizeof(float));
    return send_all(pkt, sizeof(pkt));
  }

  bool send_touch_packet(uint32_t finger, uint32_t phase, float u, float v, int64_t time_ns) {
    uint32_t pkt[10]{};
    const uint64_t ts = static_cast<uint64_t>(time_ns);
    pkt[0] = kTimeMagic;
    pkt[1] = static_cast<uint32_t>(ts & 0xffffffffu);
    pkt[2] = static_cast<uint32_t>(ts >> 32);
    pkt[3] = 0;
    pkt[4] = 0;
    pkt[5] = kTouchMagic;
    pkt[6] = std::min<uint32_t>(finger, 4u);
    pkt[7] = phase;
    memcpy(&pkt[8], &u, sizeof(float));
    memcpy(&pkt[9], &v, sizeof(float));
    return send_all(pkt, sizeof(pkt));
  }

  bool deliver(const Event& ev) {
    if (ev.kind == Kind::HomeKey) {
      uint32_t down[5] = {kKeyMagic, 12, 64, 1, 0};
      uint32_t up[5] = {kKeyMagic, 12, 64, 0, 0};
      if (!send_all(down, sizeof(down))) return false;
      usleep(60000);
      return send_all(up, sizeof(up));
    }
    const uint32_t fi = std::min<uint32_t>(ev.finger, 4u);
    uint32_t phase = 0;
    int64_t stamp_ns = ev.time_ns;
    if (ev.kind == Kind::TouchDown) {
      // Keep a brief per-finger inter-tap gap so rapid sequential taps on the same finger
      // never collide in UIKit, without stalling simultaneous multi-finger typing.
      if (last_up_ns_[fi] > 0) {
        const int64_t gap_us = (monotonic_ns() - last_up_ns_[fi]) / 1000;
        if (gap_us >= 0 && gap_us < 28000) {
          usleep(static_cast<useconds_t>(28000 - gap_us));
          stamp_ns = monotonic_ns();
        }
      }
      last_down_ns_[fi] = monotonic_ns();
      phase = 0;
    } else if (ev.kind == Kind::TouchMove) {
      phase = 1;
    } else if (ev.kind == Kind::TouchCancel) {
      last_up_ns_[fi] = monotonic_ns();
      phase = 3;
    } else {
      // Ensure quick taps stay down at least 55ms (>3 frames at 60Hz) so visionOS UI animations
      // and keyboard key presses never coalesce Down+Up into a dropped tap.
      if (!ev.was_drag && last_down_ns_[fi] > 0) {
        const int64_t held_us = (monotonic_ns() - last_down_ns_[fi]) / 1000;
        if (held_us >= 0 && held_us < 55000) {
          usleep(static_cast<useconds_t>(55000 - held_us));
          stamp_ns = monotonic_ns();
        }
      }
      last_up_ns_[fi] = monotonic_ns();
      phase = 2;
    }
    return send_touch_packet(fi, phase, ev.u, ev.v, stamp_ns);
  }

  void run() {
    while (true) {
      bool has_pose = false;
      float pos[3]{};
      float quat[4]{0.0f, 0.0f, 0.0f, 1.0f};
      uint32_t pflags = 1;
      bool has_gaze = false;
      float gpos[3]{};
      float gquat[4]{0.0f, 0.0f, 0.0f, 1.0f};
      bool has_ev = false;
      Event ev{};
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this] {
          return !running_ || !queue_.empty() || has_pending_pose_ || has_pending_gaze_;
        });
        if (!running_ && queue_.empty() && !has_pending_pose_ && !has_pending_gaze_) break;
        // Stop a grabbed window before lifting the contact. Pose samples and
        // subsequent user input wake this wait; ordinary scrolls never wait.
        if (running_ && !has_pending_pose_ && !has_pending_gaze_ &&
            queue_.size() == 1 && queue_.front().release_at_ns) {
          const auto remaining = queue_.front().release_at_ns - monotonic_ns();
          if (remaining > 0) cv_.wait_for(lk, std::chrono::nanoseconds(remaining));
        }
        if (has_pending_pose_) {
          has_pose = true;
          memcpy(pos, pending_pos_, sizeof(pos));
          memcpy(quat, pending_quat_, sizeof(quat));
          pflags = pending_flags_;
          has_pending_pose_ = false;
        }
        if (has_pending_gaze_) {
          has_gaze = true;
          memcpy(gpos, pending_gaze_pos_, sizeof(gpos));
          memcpy(gquat, pending_gaze_quat_, sizeof(gquat));
          has_pending_gaze_ = false;
        }
        if (!queue_.empty() && (!running_ || queue_.size()>1 ||
            queue_.front().release_at_ns <= monotonic_ns())) {
          has_ev = true;
          ev = queue_.front();
          if (ev.release_at_ns)
            ev.time_ns = queue_.size()>1 ? queue_[1].time_ns : monotonic_ns();
          queue_.pop_front();
        }
      }
      if (has_pose) {
        if (ensure_connected()) {
          if (send_head_pose_packet(pos, quat, pflags)) {
            pose_sent_count_.fetch_add(1, std::memory_order_relaxed);
          } else {
            close_sock();
          }
        }
      }
      if (has_gaze) {
        if (ensure_connected()) {
          if (send_head_pose_packet(gpos, gquat, 2u)) {
            gaze_sent_count_.fetch_add(1, std::memory_order_relaxed);
          } else {
            close_sock();
          }
        }
      }
      if (has_ev) {
        if (!ensure_connected() || !deliver(ev)) {
          close_sock();
          if (ensure_connected()) {
            if (!deliver(ev)) {
              close_sock();
              LOGW("Panel input delivery failed after reconnect");
            }
          }
        }
      }
    }
    close_sock();
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Event> queue_;
  std::thread worker_;
  bool running_ = false;
  int sock_ = -1;
  int64_t last_down_ns_[5]{};
  int64_t last_up_ns_[5]{};
  int64_t last_connect_fail_ms_ = 0;
  bool has_pending_pose_ = false;
  float pending_pos_[3]{};
  float pending_quat_[4]{0.0f, 0.0f, 0.0f, 1.0f};
  uint32_t pending_flags_ = 1;
  bool has_pending_gaze_ = false;
  float pending_gaze_pos_[3]{};
  float pending_gaze_quat_[4]{0.0f, 0.0f, 0.0f, 1.0f};
  std::atomic<uint64_t> pose_sent_count_{0};
  std::atomic<uint64_t> gaze_sent_count_{0};
};

struct ImportedBuffer {
  uint64_t id = 0;
  AHardwareBuffer* ahb = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct RetiredVk {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct DisplayState {
  std::mutex mu;
  int listen_fd = -1;
  int client_fd = -1;
  ImportedBuffer buffers[kMaxBuffers];
  std::vector<RetiredVk> retired_vk;
  // Decoupled ready vs pending presentation slots: pending holds the newest frame whose
  // acquire fence may still be in flight on Turnip; ready holds the last GPU-complete frame
  // so xr_main_thread never blocks or flashes a transparent blank frame while waiting.
  int ready_idx = -1;
  uint32_t ready_seq = 0;
  int pending_idx = -1;
  uint32_t pending_seq = 0;
  int pending_acquire_fence = -1;
  uint64_t frame_count = 0;
  bool dirty = false;
};

JavaVM* g_vm = nullptr;
jobject g_activity = nullptr;
std::atomic<bool> g_running{false};
std::atomic<bool> g_exit_requested{false};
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

// Queues Vulkan handles for destruction on the XR thread after the GPU fence retires.
// Never call vkDestroyImage/vkFreeMemory directly from display_link_thread.
void retire_imported_vk_locked(ImportedBuffer& b) {
  if (b.image != VK_NULL_HANDLE || b.memory != VK_NULL_HANDLE) {
    g_disp.retired_vk.push_back({b.image, b.memory});
    b.image = VK_NULL_HANDLE;
    b.memory = VK_NULL_HANDLE;
  }
}

void flush_retired_vk() {
  std::vector<RetiredVk> batch;
  {
    std::lock_guard<std::mutex> lk(g_disp.mu);
    batch.swap(g_disp.retired_vk);
  }
  if (g_vk_device == VK_NULL_HANDLE) return;
  for (auto& r : batch) {
    if (r.image != VK_NULL_HANDLE) vkDestroyImage(g_vk_device, r.image, nullptr);
    if (r.memory != VK_NULL_HANDLE) vkFreeMemory(g_vk_device, r.memory, nullptr);
  }
}

void release_buffer_slot(ImportedBuffer& b) {
  retire_imported_vk_locked(b);
  if (b.ahb) {
    AHardwareBuffer_release(b.ahb);
    b.ahb = nullptr;
  }
  b.id = 0;
  b.width = 0;
  b.height = 0;
  b.format = VK_FORMAT_UNDEFINED;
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
  b.format = format;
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
        if (slot < 0) {
          LOGW("Display registration limit reached");
          AHardwareBuffer_release(ahb);
          continue;
        }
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
            if (g_disp.pending_idx >= 0) {
              // Drop superseded unconsumed pending frame and ACK it immediately so gpu-host never stalls.
              old_seq = g_disp.pending_seq;
              had_old = true;
            }
            if (g_disp.pending_acquire_fence >= 0) close(g_disp.pending_acquire_fence);
            g_disp.pending_idx = found;
            g_disp.pending_seq = seq;
            g_disp.pending_acquire_fence = fence;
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
      if (g_disp.pending_acquire_fence >= 0) {
        close(g_disp.pending_acquire_fence);
        g_disp.pending_acquire_fence = -1;
      }
      g_disp.ready_idx = -1;
      g_disp.ready_seq = 0;
      g_disp.pending_idx = -1;
      g_disp.pending_seq = 0;
      g_disp.frame_count = 0;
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

// A run-as request captures the actual OpenXR destination, after the AHB copy.
struct QuadReadback {
  VkBuffer buffer{};
  VkDeviceMemory memory{};
  void* mapped = nullptr;
  static constexpr auto request = "/data/data/dev.visiondroid.vr/cache/capture-quad";
  static constexpr auto output = "/data/data/dev.visiondroid.vr/cache/quad.rgba";
  static constexpr size_t bytes = kQuadWidth * kQuadHeight * 4;
  static bool pending() { return access(request, F_OK) == 0; }
  bool prepare() {
    if (access(request, F_OK) != 0 || unlink(request) != 0) return false;
    return allocate(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  }
  bool allocate(size_t size, VkBufferUsageFlags usage, bool persistent_map = false) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    if (vkCreateBuffer(g_vk_device, &info, nullptr, &buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk_device, buffer, &req);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(g_vk_phys, &props);
    constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
      if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) {
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.memoryTypeIndex = i;
        alloc.allocationSize = req.size;
        if (vkAllocateMemory(g_vk_device, &alloc, nullptr, &memory) != VK_SUCCESS) continue;
        if (vkBindBufferMemory(g_vk_device, buffer, memory, 0) != VK_SUCCESS) {
          vkFreeMemory(g_vk_device, memory, nullptr);
          memory = VK_NULL_HANDLE;
          continue;
        }
        if (persistent_map) {
          if (vkMapMemory(g_vk_device, memory, 0, size, 0, &mapped) != VK_SUCCESS) {
            mapped = nullptr;
            reset();
            return false;
          }
        }
        return true;
      }
    }
    return false;
  }
  void save() {
    void* data = mapped;
    bool temp_map = false;
    if (!data) {
      if (vkMapMemory(g_vk_device, memory, 0, bytes, 0, &data) != VK_SUCCESS) return;
      temp_map = true;
    }
    if (FILE* file = fopen(output, "wb")) {
      const size_t n = fwrite(data, 1, bytes, file);
      fclose(file);
      LOGI("Quad capture bytes=%zu", n);
    }
    if (temp_map) vkUnmapMemory(g_vk_device, memory);
  }
  void reset() {
    if (g_vk_device != VK_NULL_HANDLE) {
      if (mapped && memory) {
        vkUnmapMemory(g_vk_device, memory);
        mapped = nullptr;
      }
      if (buffer) {
        vkDestroyBuffer(g_vk_device, buffer, nullptr);
        buffer = VK_NULL_HANDLE;
      }
      if (memory) {
        vkFreeMemory(g_vk_device, memory, nullptr);
        memory = VK_NULL_HANDLE;
      }
    }
    mapped = nullptr;
  }
  ~QuadReadback() { reset(); }
};

struct SplashBufferState {
  std::mutex mu;
  std::vector<uint8_t> rgba;
  uint64_t version = 0;
  uint8_t dot_rgba[idroid_vr::kAtlasWidth * idroid_vr::kAtlasHeight * 4]{};
  bool dot_ready = false;
  idroid_vr::BootSnapshot snapshot{};
};

SplashBufferState g_splash;

void copy_to_image_barrier(VkCommandBuffer cmd) {
  VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, 1, &barrier, 0, nullptr, 0, nullptr);
}

struct PreviewControls {
  XrActionSet actions{};
  XrAction aim_r{}, trigger_r{}, grip_r{}, home_r{}, recenter_r{}, stick_r{}, stick_click_r{}, haptic_r{};
  XrAction aim_l{}, trigger_l{}, grip_l{}, home_l{}, recenter_l{}, stick_l{}, stick_click_l{}, haptic_l{};
  XrSpace ray_r{}, ray_l{};
  PFN_xrCreateHandTrackerEXT pfn_create_hand_tracker = nullptr;
  PFN_xrDestroyHandTrackerEXT pfn_destroy_hand_tracker = nullptr;
  PFN_xrLocateHandJointsEXT pfn_locate_hand_joints = nullptr;
  XrHandTrackerEXT left_hand = XR_NULL_HANDLE;
  XrHandTrackerEXT right_hand = XR_NULL_HANDLE;
  bool has_hand_aim = false;
  int last_input_source = 0;  // 0=none, 1=right touch, 2=left touch, 3=hands
  int active_hand = 0;        // 0=right, 1=left
  idroid_vr::HandGestureEdge hand_edges;
  idroid_vr::HandChoice choice;
  idroid_vr::PinchLatch right_latch, left_latch;
  idroid_vr::DirectPokeTracker direct_poke[2];
  idroid_vr::ExitHold exit_buttons;
  int hand_bits = 0, aim_bits = 0, fallback_bits = 0;
  int direct_bits = 0;
  bool direct_mode = false;
  uint64_t direct_tap_count = 0;
  int64_t last_controller_ms = -1000;
  idroid_vr::PinchPointer pinch_pointer;
  idroid_vr::HandleTarget handle;
  QuadReadback handle_pixels;
  bool handle_hover = false, handle_grab = false, probe_failed = false;
  uint64_t handle_count = 0;
  bool hand_profile = false, optical_only = false;
  XrAction point_action[2]{}, pinch_action[2]{};
  XrSpace hand_space[2]{};
  int action_bits = 0;
  uint64_t drag_count = 0, tap_count = 0;
  int selected_pointer = -1;
  uint64_t pinch_count = 0;
  bool focused = false;
  idroid_vr::CursorSmoother cursor_smoother;
  idroid_vr::TouchGestureTracker touch_tracker;
  idroid_vr::ThumbstickScroller stick_scroller;
  idroid_vr::SpatialQuadPose quad_pose{};
  idroid_vr::HeadPoseReference head_ref{};
  bool use_projection_6dof = true;
  // Keep the mono camera level in LOCAL space. The compositor can now rotate
  // every refresh without waiting for a new guest frame. Translation still
  // comes from VIEW. A/X resets the reference for both image and pointing.
  bool comfort = true;
  XrQuaternionf camera_orientation() const {
    if (!comfort || !head_ref.initialized) return last_head_pose.orientation;
    const float half = head_ref.orig_yaw * 0.5f;
    return {0.f, std::sin(half), 0.f, std::cos(half)};
  }
  bool use_cylinder = false;
  bool last_head_valid = false;
  XrPosef last_head_pose{{0, 0, 0, 1}, {0, 0, 0}};
  bool has_test_pose = false;
  float test_pose_pos[3]{};
  float test_pose_quat[4]{0.0f, 0.0f, 0.0f, 1.0f};
  bool has_test_gaze = false;
  bool test_gaze_uv_mode = false;
  float test_gaze_uv[2]{0.5f, 0.5f};
  float test_gaze_pos[3]{};
  float test_gaze_quat[4]{0.0f, 0.0f, 0.0f, 1.0f};
  PanelInputClient panel_input;
  int x = -1, y = -1;
  int x2 = -1, y2 = -1;
  bool pointer2_pressed = false;
  float direct_prox[2]{0.0f, 0.0f};
  bool skip_pressed = false;
  bool last_home = false;
  bool last_recenter = false;
  bool last_stick_click = false;
  bool backdrop_dim = false;
  bool pointer_pressed = false;
  int64_t last_update_ms = 0;
  idroid_vr::ParsedPanelFlag panel_flag{};
  idroid_vr::BootStateMachine boot;
  idroid_vr::BootSnapshot snapshot{};
  QuadReadback splash_staging;
  uint64_t uploaded_splash_version = 0;
  float uploaded_splash_alpha = -1.0f;
  bool auto_home_detected = false;
  static constexpr auto flag = "/data/data/dev.visiondroid.vr/cache/preview-panel";
  static constexpr auto flag_tmp = "/data/data/dev.visiondroid.vr/cache/preview-panel.tmp";
  static constexpr auto display_mode_path = "/data/data/dev.visiondroid.vr/files/visionos/display-mode.txt";
  static constexpr auto test_pose_path = "/data/data/dev.visiondroid.vr/cache/test-head-pose.txt";
  static constexpr auto test_gaze_path = "/data/data/dev.visiondroid.vr/cache/test-gaze-pose.txt";
  static constexpr size_t splash_bytes = idroid_vr::kSplashWidth * idroid_vr::kSplashHeight * 4;

  void load_display_mode(bool enable_cylinder) {
    use_projection_6dof = true;
    use_cylinder = enable_cylinder;
    FILE* f = fopen(display_mode_path, "r");
    if (!f) return;
    char buf[64]{};
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    for (size_t i = 0; i < n; ++i) {
      if (buf[i] == '\r' || buf[i] == '\n' || buf[i] == ' ') {
        buf[i] = '\0';
        break;
      }
    }
    if (strcmp(buf, "cylinder") == 0) {
      use_projection_6dof = false;
      use_cylinder = enable_cylinder;
    } else if (strcmp(buf, "quad") == 0) {
      use_projection_6dof = false;
      use_cylinder = false;
    } else if (strcmp(buf, "projection") == 0 || strcmp(buf, "6dof") == 0) {
      comfort = false;
      use_projection_6dof = true;
    }
  }

  void poll_test_pose() {
    FILE* f = fopen(test_pose_path, "r");
    if (!f) {
      has_test_pose = false;
    } else {
      float p[3]{}, q[4]{0.0f, 0.0f, 0.0f, 1.0f};
      const int n = fscanf(f, "%f %f %f %f %f %f %f", &p[0], &p[1], &p[2], &q[0], &q[1], &q[2], &q[3]);
      fclose(f);
      if (n == 7) {
        memcpy(test_pose_pos, p, sizeof(p));
        memcpy(test_pose_quat, q, sizeof(q));
        has_test_pose = true;
      } else {
        has_test_pose = false;
      }
    }
    FILE* gf = fopen(test_gaze_path, "r");
    if (!gf) {
      has_test_gaze = false;
      return;
    }
    float v[7]{};
    const int gn = fscanf(gf, "%f %f %f %f %f %f %f",
                          &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]);
    fclose(gf);
    if (gn == 7) {
      memcpy(test_gaze_pos, v, 3 * sizeof(float));
      memcpy(test_gaze_quat, v + 3, 4 * sizeof(float));
      test_gaze_uv_mode = false;
      has_test_gaze = true;
    } else if (gn == 2) {
      test_gaze_uv[0] = std::clamp(v[0], 0.0f, 1.0f);
      test_gaze_uv[1] = std::clamp(v[1], 0.0f, 1.0f);
      test_gaze_uv_mode = true;
      has_test_gaze = true;
    } else {
      has_test_gaze = false;
    }
  }

  void poll_flag() {
    FILE* f = fopen(flag, "r");
    if (!f) {
      panel_flag = {};
      auto_home_detected = false;
      return;
    }
    char buf[256]{};
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return;  // Ignore transient empty reads during non-atomic shell writes.
    buf[n] = '\0';
    idroid_vr::ParsedPanelFlag parsed = idroid_vr::parse_panel_flag(buf);
    if (parsed.mode == idroid_vr::PanelFlagMode::Absent) return;
    if (auto_home_detected && parsed.mode == idroid_vr::PanelFlagMode::Loading) return;
    panel_flag = parsed;
  }

  void mark_active_flag() {
    auto_home_detected = true;
    panel_flag.mode = idroid_vr::PanelFlagMode::Active;
    panel_flag.percent_hint = 100;
    if (FILE* f = fopen(flag_tmp, "wb")) {
      fwrite("Active\n", 1, 7, f);
      fclose(f);
      rename(flag_tmp, flag);
    }
  }

  bool need_auto_home_probe(uint64_t tick, uint64_t frame_count) const {
    return snapshot.visual == idroid_vr::SplashVisual::Showing &&
           panel_flag.mode == idroid_vr::PanelFlagMode::Loading &&
           !auto_home_detected && frame_count >= 600 && (tick % 45 == 0);
  }

  void init_hands(XrInstance instance, XrSession session, bool enable_hands, bool enable_aim) {
    if (!enable_hands) return;
    xrGetInstanceProcAddr(instance, "xrCreateHandTrackerEXT",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_create_hand_tracker));
    xrGetInstanceProcAddr(instance, "xrDestroyHandTrackerEXT",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_destroy_hand_tracker));
    xrGetInstanceProcAddr(instance, "xrLocateHandJointsEXT",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_locate_hand_joints));
    if (!pfn_create_hand_tracker || !pfn_destroy_hand_tracker || !pfn_locate_hand_joints) {
      LOGW("XR_EXT_hand_tracking function pointers unavailable");
      return;
    }
    has_hand_aim = enable_aim;
    auto make_hand = [&](XrHandEXT side, XrHandTrackerEXT& tracker) {
      XrHandTrackerCreateInfoEXT ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
      XrHandTrackingDataSourceEXT source = XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT;
      XrHandTrackingDataSourceInfoEXT src{XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT};
      src.requestedDataSourceCount = 1;
      src.requestedDataSources = &source;
      if (optical_only) ci.next = &src;
      ci.hand = side;
      ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
      if (XR_SUCCEEDED(pfn_create_hand_tracker(session, &ci, &tracker))) return true;
      if (!ci.next) return false;
      ci.next = nullptr;
      return XR_SUCCEEDED(pfn_create_hand_tracker(session, &ci, &tracker));
    };
    const bool ok_l = make_hand(XR_HAND_LEFT_EXT, left_hand);
    const bool ok_r = make_hand(XR_HAND_RIGHT_EXT, right_hand);
    LOGI("Quest 3 Hand Tracking active (left=%d right=%d aim=%d)", ok_l ? 1 : 0, ok_r ? 1 : 0,
         has_hand_aim ? 1 : 0);
  }

  void destroy_hands() {
    if (pfn_destroy_hand_tracker) {
      if (left_hand != XR_NULL_HANDLE) {
        pfn_destroy_hand_tracker(left_hand);
        left_hand = XR_NULL_HANDLE;
      }
      if (right_hand != XR_NULL_HANDLE) {
        pfn_destroy_hand_tracker(right_hand);
        right_hand = XR_NULL_HANDLE;
      }
    }
  }

  void init(XrInstance instance, XrSession session, bool enable_hands, bool enable_aim,
            bool enable_cylinder) {
    direct_poke[0].finger_id = 0;
    direct_poke[1].finger_id = 1;
    load_display_mode(enable_cylinder);
    quad_pose.distance = enable_cylinder ? idroid_vr::kCylinderDefaultDistance
                                         : idroid_vr::kQuadDefaultDistance;
    quad_pose.width = idroid_vr::kQuadWorldWidth;
    quad_pose.height = idroid_vr::kQuadWorldWidth / kQuadAspect;
    poll_flag();
    boot.reset(monotonic_ms(),
               panel_flag.mode == idroid_vr::PanelFlagMode::Loading ||
                   panel_flag.mode == idroid_vr::PanelFlagMode::Failed);
    panel_input.start();
    init_hands(instance, session, enable_hands, enable_aim);

    XrActionSetCreateInfo ci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(ci.actionSetName, "panel");
    strcpy(ci.localizedActionSetName, "Preview panel");
    if (XR_FAILED(xrCreateActionSet(instance, &ci, &actions))) return;
    auto make = [&](XrAction& a, const char* name, XrActionType type) {
      XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
      strcpy(info.actionName, name);
      strcpy(info.localizedActionName, name);
      info.actionType = type;
      return XR_SUCCEEDED(xrCreateAction(actions, &info, &a));
    };
    if (!make(aim_r, "point_right", XR_ACTION_TYPE_POSE_INPUT) ||
        !make(trigger_r, "select_right", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(grip_r, "grab_right", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(home_r, "home_right", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(recenter_r, "recenter_right", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(stick_r, "scroll_right", XR_ACTION_TYPE_VECTOR2F_INPUT) ||
        !make(stick_click_r, "dim_right", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(haptic_r, "haptic_right", XR_ACTION_TYPE_VIBRATION_OUTPUT) ||
        !make(aim_l, "point_left", XR_ACTION_TYPE_POSE_INPUT) ||
        !make(trigger_l, "select_left", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(grip_l, "grab_left", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(home_l, "home_left", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(recenter_l, "recenter_left", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(stick_l, "scroll_left", XR_ACTION_TYPE_VECTOR2F_INPUT) ||
        !make(stick_click_l, "dim_left", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(haptic_l, "haptic_left", XR_ACTION_TYPE_VIBRATION_OUTPUT)) {
      return;
    }
    auto path = [&](const char* s) {
      XrPath p = XR_NULL_PATH;
      xrStringToPath(instance, s, &p);
      return p;
    };
    XrActionSuggestedBinding bindings[] = {
        {aim_r, path("/user/hand/right/input/aim/pose")},
        {trigger_r, path("/user/hand/right/input/trigger/value")},
        {grip_r, path("/user/hand/right/input/squeeze/value")},
        {home_r, path("/user/hand/right/input/b/click")},
        {recenter_r, path("/user/hand/right/input/a/click")},
        {stick_r, path("/user/hand/right/input/thumbstick")},
        {stick_click_r, path("/user/hand/right/input/thumbstick/click")},
        {haptic_r, path("/user/hand/right/output/haptic")},
        {aim_l, path("/user/hand/left/input/aim/pose")},
        {trigger_l, path("/user/hand/left/input/trigger/value")},
        {grip_l, path("/user/hand/left/input/squeeze/value")},
        {home_l, path("/user/hand/left/input/y/click")},
        {recenter_l, path("/user/hand/left/input/x/click")},
        {stick_l, path("/user/hand/left/input/thumbstick")},
        {stick_click_l, path("/user/hand/left/input/thumbstick/click")},
        {haptic_l, path("/user/hand/left/output/haptic")},
    };
    XrInteractionProfileSuggestedBinding suggestion{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggestion.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
    suggestion.countSuggestedBindings = static_cast<uint32_t>(sizeof(bindings) / sizeof(bindings[0]));
    suggestion.suggestedBindings = bindings;
    if (!check_xr(xrSuggestInteractionProfileBindings(instance, &suggestion), "suggest Touch")) return;
    // Independent optical hand profile. Keep controller actions separate so
    // one physical pinch cannot arrive as both a trigger and a hand click.
    if (hand_profile) {
      hand_profile = make(point_action[0], "hand_point_r", XR_ACTION_TYPE_POSE_INPUT) &&
                     make(point_action[1], "hand_point_l", XR_ACTION_TYPE_POSE_INPUT) &&
                     make(pinch_action[0], "hand_pinch_r", XR_ACTION_TYPE_FLOAT_INPUT) &&
                     make(pinch_action[1], "hand_pinch_l", XR_ACTION_TYPE_FLOAT_INPUT);
      if (hand_profile) {
        XrActionSuggestedBinding hands[] = {
          {point_action[0], path("/user/hand/right/input/aim/pose")},
          {point_action[1], path("/user/hand/left/input/aim/pose")},
          {pinch_action[0], path("/user/hand/right/input/pinch_ext/value")},
          {pinch_action[1], path("/user/hand/left/input/pinch_ext/value")},
        };
        suggestion.interactionProfile = path("/interaction_profiles/ext/hand_interaction_ext");
        suggestion.countSuggestedBindings = 4;
        suggestion.suggestedBindings = hands;
        hand_profile = check_xr(xrSuggestInteractionProfileBindings(instance, &suggestion), "suggest hands");
      }
    }
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &actions;
    if (!check_xr(xrAttachSessionActionSets(session, &attach), "attach Touch")) return;
    auto make_ray = [&](XrAction act, XrSpace& sp, const char* label) {
      XrActionSpaceCreateInfo space{XR_TYPE_ACTION_SPACE_CREATE_INFO};
      space.action = act;
      space.poseInActionSpace.orientation.w = 1;
      return check_xr(xrCreateActionSpace(session, &space, &sp), label);
    };
    if (hand_profile) {
      hand_profile = make_ray(point_action[0], hand_space[0], "right hand space") &&
                     make_ray(point_action[1], hand_space[1], "left hand space");
    }
    LOGI("Hand actions attached=%d optical request=%d", hand_profile, optical_only);
    make_ray(aim_r, ray_r, "right aim space");
    make_ray(aim_l, ray_l, "left aim space");
    LOGI("Left + Right Touch controls attached (aim, trigger, grip-move/zoom, A/X recenter, B/Y home, stick-click dim, haptics)");
  }

  void pulse_haptic(XrSession session, int hand_idx, int64_t duration_ns, float amplitude, float freq_hz) const {
    const int idx = (hand_idx < 0) ? active_hand : hand_idx;
    XrAction act = (idx == 0) ? haptic_r : haptic_l;
    if (act == XR_NULL_HANDLE) return;
    XrHapticActionInfo hai{XR_TYPE_HAPTIC_ACTION_INFO};
    hai.action = act;
    XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
    vib.duration = duration_ns;
    vib.frequency = freq_hz;
    vib.amplitude = amplitude;
    xrApplyHapticFeedback(session, &hai, reinterpret_cast<const XrHapticBaseHeader*>(&vib));
  }

  ~PreviewControls() {
    panel_input.stop();
  }

  bool is_touching() const {
    return pointer_pressed || pointer2_pressed || touch_tracker.is_down || stick_scroller.active ||
           direct_poke[0].gesture.is_down || direct_poke[1].gesture.is_down;
  }

  void release_direct_touches() {
    for (int i = 0; i < 2; ++i) {
      panel_input.push_touch(direct_poke[i].release(kQuadWidth, kQuadHeight));
    }
    direct_mode = false;
    direct_bits = 0;
    direct_prox[0] = direct_prox[1] = 0.0f;
  }

  struct ControllerSample {
    bool active = false;
    bool ray_valid = false;
    bool plane_ok = false;
    bool inside_quad = false;
    XrPosef pose{{0, 0, 0, 1}, {0, 0, 0}};
    float trigger_val = 0.0f;
    float grip_val = 0.0f;
    float stick_x = 0.0f;
    float stick_y = 0.0f;
    bool stick_active = false;
    bool home_down = false;
    bool recenter_down = false;
    bool stick_click_down = false;
    float px = 0.0f;
    float py = 0.0f;
  };

  ControllerSample sample_controller(XrSession session, XrSpace local, XrTime time,
                                     XrSpace aim_space, XrAction trig_act, XrAction grip_act,
                                     XrAction home_act, XrAction rec_act,
                                     XrAction stick_act, XrAction stick_clk_act) const {
    ControllerSample out{};
    if (aim_space == XR_NULL_HANDLE) return out;
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};

    info.action = trig_act;
    XrActionStateFloat trig{XR_TYPE_ACTION_STATE_FLOAT};
    if (xrGetActionStateFloat(session, &info, &trig) == XR_SUCCESS && trig.isActive) {
      out.active = true;
      out.trigger_val = trig.currentState;
    }

    info.action = grip_act;
    XrActionStateFloat grip{XR_TYPE_ACTION_STATE_FLOAT};
    if (xrGetActionStateFloat(session, &info, &grip) == XR_SUCCESS && grip.isActive) {
      out.active = true;
      out.grip_val = grip.currentState;
    }

    info.action = home_act;
    XrActionStateBoolean hm{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (xrGetActionStateBoolean(session, &info, &hm) == XR_SUCCESS && hm.isActive) {
      out.home_down = (hm.currentState == XR_TRUE);
    }

    info.action = rec_act;
    XrActionStateBoolean rc{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (xrGetActionStateBoolean(session, &info, &rc) == XR_SUCCESS && rc.isActive) {
      out.recenter_down = (rc.currentState == XR_TRUE);
    }

    info.action = stick_clk_act;
    XrActionStateBoolean sc{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (xrGetActionStateBoolean(session, &info, &sc) == XR_SUCCESS && sc.isActive) {
      out.stick_click_down = (sc.currentState == XR_TRUE);
    }

    info.action = stick_act;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    if (xrGetActionStateVector2f(session, &info, &st) == XR_SUCCESS && st.isActive) {
      out.stick_active = true;
      out.stick_x = st.currentState.x;
      out.stick_y = st.currentState.y;
    }

    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    constexpr auto valid =
        XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if (XR_SUCCEEDED(xrLocateSpace(aim_space, local, time, &loc)) &&
        (loc.locationFlags & valid) == valid) {
      out.ray_valid = true;
      out.pose = loc.pose;
      float u = 0.0f, v = 0.0f;
      const auto& p = loc.pose.position;
      const auto& q = loc.pose.orientation;
      bool hit_surface = false;
      if (use_projection_6dof && snapshot.visual == idroid_vr::SplashVisual::Active && last_head_valid) {
        const auto& hp = last_head_pose.position;
        const auto hq = camera_orientation();
        hit_surface = idroid_vr::project_ray_to_view_frustum(
            p.x, p.y, p.z, q.x, q.y, q.z, q.w, hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w,
            idroid_vr::kSpatialAimDistance, idroid_vr::kVisionOsTanH, idroid_vr::kVisionOsTanV, u, v);
      } else {
        hit_surface =
            use_cylinder
                ? idroid_vr::intersect_oriented_cylinder(p.x, p.y, p.z, q.x, q.y, q.z, q.w,
                                                         quad_pose, kQuadAspect, u, v)
                : idroid_vr::intersect_oriented_quad_plane(p.x, p.y, p.z, q.x, q.y, q.z, q.w,
                                                           quad_pose, u, v);
      }
      if (hit_surface) {
        out.plane_ok = true;
        out.px = u * static_cast<float>(kQuadWidth);
        out.py = v * static_cast<float>(kQuadHeight);
        if (u >= 0.0f && u < 1.0f && v >= 0.0f && v < 1.0f) {
          out.inside_quad = true;
        }
      }
    }
    return out;
  }

  struct HandSample {
    bool tracked = false;
    bool aim_valid = false;
    bool fallback = false;
    bool base_valid = false;
    float bx = 0, by = 0;
    bool hit = false;
    bool plane_valid = false;
    int hx = -1, hy = -1;
    float plane_x = 0.0f, plane_y = 0.0f;
    bool index_pinching = false;
    float index_strength = 0.0f;
    bool middle_pinching = false;
    float middle_strength = 0.0f;
    bool menu_pressed = false;
    bool system_gesture = false;
    bool direct_valid = false;
    float direct_u = 0.0f, direct_v = 0.0f;
    float direct_dist = idroid_vr::kDirectHoverMaxDist;
  };

  HandSample sample_hand(XrHandTrackerEXT tracker, XrSpace local, XrTime time) {
    HandSample out{};
    if (tracker == XR_NULL_HANDLE || !pfn_locate_hand_joints) return out;
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
    XrHandTrackingAimStateFB aim_state{XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
    XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
    locs.next = has_hand_aim ? &aim_state : nullptr;
    locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
    locs.jointLocations = joints;
    XrHandJointsLocateInfoEXT info{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
    info.baseSpace = local;
    info.time = time;
    if (XR_FAILED(pfn_locate_hand_joints(tracker, &info, &locs)) || !locs.isActive) return out;
    out.tracked = true;

    auto project_ray = [&](const XrVector3f& p, const XrQuaternionf& q) {
      float u = 0.0f, v = 0.0f;
      bool hit_surface = false;
      if (use_projection_6dof && snapshot.visual == idroid_vr::SplashVisual::Active && last_head_valid) {
        const auto& hp = last_head_pose.position;
        const auto hq = camera_orientation();
        hit_surface = idroid_vr::project_ray_to_view_frustum(
            p.x, p.y, p.z, q.x, q.y, q.z, q.w, hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w,
            idroid_vr::kSpatialAimDistance, idroid_vr::kVisionOsTanH, idroid_vr::kVisionOsTanV, u, v);
      } else {
        hit_surface =
            use_cylinder
                ? idroid_vr::intersect_oriented_cylinder(p.x, p.y, p.z, q.x, q.y, q.z, q.w,
                                                         quad_pose, kQuadAspect, u, v)
                : idroid_vr::intersect_oriented_quad_plane(p.x, p.y, p.z, q.x, q.y, q.z, q.w,
                                                           quad_pose, u, v);
      }
      if (hit_surface) {
        out.plane_valid = true;
        out.plane_x = u * static_cast<float>(kQuadWidth);
        out.plane_y = v * static_cast<float>(kQuadHeight);
        if (u >= 0.0f && u < 1.0f && v >= 0.0f && v < 1.0f) {
          out.hit = true;
          out.hx = static_cast<int>(out.plane_x);
          out.hy = static_cast<int>(out.plane_y);
        }
      }
    };

    if (has_hand_aim) {
      out.aim_valid = (aim_state.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB) != 0;
      out.index_pinching = (aim_state.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;
      out.index_strength = aim_state.pinchStrengthIndex;
      out.middle_pinching = (aim_state.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) != 0;
      out.middle_strength = aim_state.pinchStrengthMiddle;
      out.menu_pressed = (aim_state.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) != 0;
      out.system_gesture = (aim_state.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) != 0;
      if (out.aim_valid) {
        project_ray(aim_state.aimPose.position, aim_state.aimPose.orientation);
      }
      // Leave palm-up and Meta menu gestures entirely to the runtime.
      if (out.system_gesture || out.menu_pressed) {
        out.hit = out.plane_valid = out.index_pinching = false;
        out.index_strength = 0.f;
        return out;
      }
    }

    // A supported extension can still have invalid aim for an individual frame.
    constexpr auto valid =
        XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    const auto& palm = joints[XR_HAND_JOINT_PALM_EXT];
    const auto& thumb = joints[XR_HAND_JOINT_THUMB_TIP_EXT];
    const auto& index = joints[XR_HAND_JOINT_INDEX_TIP_EXT];
    const auto& knuckle = joints[XR_HAND_JOINT_INDEX_PROXIMAL_EXT];
    if (last_head_valid && (palm.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      const auto& pos = palm.pose.position;
      const auto cam = camera_orientation();
      float depth;
      idroid_vr::quat_rotate_vec_inv(cam.x,cam.y,cam.z,cam.w,pos.x,pos.y,pos.z,out.bx,out.by,depth);
      out.base_valid = std::isfinite(out.bx) && std::isfinite(out.by);
    }
    const auto& base = (knuckle.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ? knuckle : palm;
    if (!out.hit && last_head_valid && use_projection_6dof &&
        (base.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      const auto q = camera_orientation();
      const auto& h = last_head_pose.position;
      const auto& b = base.pose.position;
      float bx, by, bz, u, v;
      idroid_vr::quat_rotate_vec_inv(q.x, q.y, q.z, q.w, b.x-h.x, b.y-h.y, b.z-h.z, bx, by, bz);
      if (idroid_vr::knuckle_uv(bx, by, bz, tracker == right_hand, u, v)) {
        out.fallback = out.hit = out.plane_valid = true;
        out.plane_x = u * kQuadWidth;
        out.plane_y = v * kQuadHeight;
      }
    }
    if (!out.plane_valid && (palm.locationFlags & valid) == valid) {
      out.fallback = true;
      out.aim_valid = true;
      project_ray(palm.pose.position, palm.pose.orientation);
    }
    if ((thumb.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
        (index.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      const float dx = thumb.pose.position.x - index.pose.position.x;
      const float dy = thumb.pose.position.y - index.pose.position.y;
      const float dz = thumb.pose.position.z - index.pose.position.z;
      const float dist = sqrtf(dx * dx + dy * dy + dz * dz);
      out.index_pinching |= dist < 0.022f;
      out.index_strength = std::max(out.index_strength, std::clamp((0.043f - dist) / 0.028f, 0.0f, 1.0f));
    }
    // Near-field direct fingertip collision probe for virtual keyboard typing & direct taps.
    if ((index.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
        !out.system_gesture && !out.menu_pressed) {
      const auto& tip = index.pose.position;
      if (use_projection_6dof && snapshot.visual == idroid_vr::SplashVisual::Active && last_head_valid) {
        if (knuckle.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) {
          const auto& mcp = knuckle.pose.position;
          const auto& hp = last_head_pose.position;
          const auto cam = camera_orientation();
          out.direct_valid = idroid_vr::probe_direct_touch_6dof(
              tip.x, tip.y, tip.z, mcp.x, mcp.y, mcp.z, hp.x, hp.y, hp.z,
              cam.x, cam.y, cam.z, cam.w, idroid_vr::kVisionOsTanH, idroid_vr::kVisionOsTanV,
              idroid_vr::kDirectTouchPlaneZ, out.direct_u, out.direct_v, out.direct_dist);
        }
      } else if (use_cylinder) {
        out.direct_valid = idroid_vr::probe_direct_touch_cylinder(
            tip.x, tip.y, tip.z, quad_pose, kQuadAspect,
            out.direct_u, out.direct_v, out.direct_dist);
      } else {
        out.direct_valid = idroid_vr::probe_direct_touch_quad(
            tip.x, tip.y, tip.z, quad_pose,
            out.direct_u, out.direct_v, out.direct_dist);
      }
    }
    return out;
  }

  void supplement_hand(XrSession session, XrSpace local, XrTime time, int side, HandSample& h) {
    if (!hand_profile || !hand_space[side] || h.system_gesture || h.menu_pressed || !last_head_valid ||
        !use_projection_6dof) return;
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
    info.action = point_action[side];
    XrActionStatePose state{XR_TYPE_ACTION_STATE_POSE};
    if (xrGetActionStatePose(session,&info,&state) != XR_SUCCESS || !state.isActive) return;
    if (!h.hit || h.fallback) {
      XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
      constexpr auto valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
      if (XR_FAILED(xrLocateSpace(hand_space[side],local,time,&loc)) ||
          (loc.locationFlags & valid) != valid) return;
      const auto& p = loc.pose.position;
      const auto& q = loc.pose.orientation;
      const auto& hp = last_head_pose.position;
      const auto cam = camera_orientation();
      float u,v;
      if (!idroid_vr::project_ray_to_view_frustum(p.x,p.y,p.z,q.x,q.y,q.z,q.w,hp.x,hp.y,hp.z,
            cam.x,cam.y,cam.z,cam.w,idroid_vr::kSpatialAimDistance,idroid_vr::kVisionOsTanH,
            idroid_vr::kVisionOsTanV,u,v) || !(u>=0 && u<1 && v>=0 && v<1)) return;
      h.hit = h.plane_valid = h.aim_valid = h.tracked = true;
      h.fallback = false;
      h.plane_x = u*kQuadWidth; h.plane_y = v*kQuadHeight;
    }
    action_bits |= 1 << side;
    info.action = pinch_action[side];
    XrActionStateFloat pinch{XR_TYPE_ACTION_STATE_FLOAT};
    if (xrGetActionStateFloat(session,&info,&pinch) == XR_SUCCESS && pinch.isActive)
      h.index_strength = std::max(h.index_strength, pinch.currentState);
  }

  void update(XrSession session, XrSpace local, XrSpace view_space, XrTime time, uint64_t tick) {
    x = y = -1;
    x2 = y2 = -1;
    pointer_pressed = false;
    pointer2_pressed = false;
    direct_prox[0] = direct_prox[1] = 0.0f;
    if (tick % 15 == 0) poll_flag();
    if (tick % 10 == 0) poll_test_pose();
    const int64_t now_ms = monotonic_ms();
    const float dt = (last_update_ms > 0)
                         ? std::clamp(static_cast<float>(now_ms - last_update_ms) * 0.001f, 0.0f, 0.05f)
                         : 0.0f;
    last_update_ms = now_ms;

    // Track head pose for 6DoF streaming, initial auto-alignment, A/X recenter, and grab-move.
    bool head_valid = false;
    XrPosef head_pose{{0, 0, 0, 1}, {0, 0, 0}};
    if (view_space != XR_NULL_HANDLE) {
      XrSpaceLocation hloc{XR_TYPE_SPACE_LOCATION};
      constexpr auto valid =
          XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
      if (XR_SUCCEEDED(xrLocateSpace(view_space, local, time, &hloc)) &&
          (hloc.locationFlags & valid) == valid) {
        head_valid = true;
        head_pose = hloc.pose;
        if (!head_ref.initialized) {
          const auto& hp = head_pose.position;
          const auto& hq = head_pose.orientation;
          quad_pose.recenter_to_head(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w);
          head_ref.recenter(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w);
          LOGI("Auto-aligned visionOS 6DoF origin to head pose (yaw=%.1f deg)",
               head_ref.orig_yaw * 57.29578f);
        }
      }
    }
    last_head_valid = head_valid;
    last_head_pose = head_pose;

    bool display_connected = false;
    uint64_t frame_count = 0;
    {
      std::lock_guard<std::mutex> lk(g_disp.mu);
      display_connected = g_disp.client_fd >= 0;
      frame_count = g_disp.frame_count;
    }

    bool trigger_skip = false;
    bool touch_active = false;
    action_bits = 0;
    handle_hover = false;
    HandSample rh = focused ? sample_hand(right_hand, local, time) : HandSample{};
    HandSample lh = focused ? sample_hand(left_hand, local, time) : HandSample{};
    const bool system_menu = rh.system_gesture || lh.system_gesture || rh.menu_pressed || lh.menu_pressed;
    const bool allow_controls = focused && (panel_flag.mode != idroid_vr::PanelFlagMode::Absent || frame_count > 0);
    if ((ray_r != XR_NULL_HANDLE || ray_l != XR_NULL_HANDLE) && actions != XR_NULL_HANDLE) {
      XrActiveActionSet active{actions, XR_NULL_PATH};
      XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
      sync.countActiveActionSets = 1;
      sync.activeActionSets = &active;
      if (xrSyncActions(session, &sync) == XR_SUCCESS) {
        if (focused) {
          supplement_hand(session, local, time, 0, rh);
          supplement_hand(session, local, time, 1, lh);
        }
        const ControllerSample rc = sample_controller(session, local, time, ray_r, trigger_r, grip_r,
                                                      home_r, recenter_r, stick_r, stick_click_r);
        const ControllerSample lc = sample_controller(session, local, time, ray_l, trigger_l, grip_l,
                                                      home_l, recenter_l, stick_l, stick_click_l);

        const bool exit_chord = (rc.home_down && rc.recenter_down) ||
                                (lc.home_down && lc.recenter_down);
        if (exit_buttons.update(exit_chord, now_ms)) g_exit_requested.store(true);
        // Global spatial ergonomics buttons work from either controller (even during boot splash).
        const bool recenter_now = !exit_chord && (rc.recenter_down || lc.recenter_down);
        if (recenter_now && !last_recenter && head_valid) {
          const auto& hp = head_pose.position;
          const auto& hq = head_pose.orientation;
          quad_pose.recenter_to_head(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w);
          head_ref.recenter(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w);
          cursor_smoother.reset();
          pulse_haptic(session, rc.recenter_down ? 0 : 1, 20000000LL, 0.35f, 160.0f);
          LOGI("Recentered visionOS 6DoF origin (yaw=%.1f deg)",
               head_ref.orig_yaw * 57.29578f);
        }
        last_recenter = recenter_now;

        const bool stick_clk_now = rc.stick_click_down || lc.stick_click_down;
        if (stick_clk_now && !last_stick_click) {
          backdrop_dim = !backdrop_dim;
          pulse_haptic(session, rc.stick_click_down ? 0 : 1, 20000000LL, 0.35f, 160.0f);
          LOGI("Spatial dark backdrop -> %s", backdrop_dim ? "ON" : "OFF");
        }
        last_stick_click = stick_clk_now;

        // isActive only indicates that an action is bound, even on idle controllers.
        const auto engaged = [](const ControllerSample& c) {
          return c.trigger_val > .18f || c.grip_val > .3f || c.home_down || c.recenter_down ||
                 c.stick_click_down || std::hypot(c.stick_x,c.stick_y) > .25f;
        };
        if (engaged(rc) || engaged(lc)) last_controller_ms = now_ms;
        const bool hand_point = rh.hit || lh.hit || rh.direct_valid || lh.direct_valid ||
                                hand_edges.select_held || direct_mode;
        touch_active = allow_controls && (rc.ray_valid || lc.ray_valid || engaged(rc) || engaged(lc)) &&
                       (!hand_point || now_ms - last_controller_ms < 350);
        if (rc.ray_valid && !lc.ray_valid) {
          active_hand = 0;
        } else if (lc.ray_valid && !rc.ray_valid) {
          active_hand = 1;
        } else if (rc.ray_valid && lc.ray_valid && !touch_tracker.is_down && !quad_pose.grabbing) {
          const ControllerSample& cur = (active_hand == 0) ? rc : lc;
          const ControllerSample& oth = (active_hand == 0) ? lc : rc;
          const float oth_stick = std::hypot(oth.stick_x, oth.stick_y);
          const bool oth_engaged = oth.trigger_val > 0.35f || oth.grip_val > 0.55f || oth_stick > 0.35f;
          if (oth_engaged || (!cur.inside_quad && oth.inside_quad)) {
            active_hand = 1 - active_hand;
            cursor_smoother.reset();
          }
        }

        const ControllerSample& ctl = (active_hand == 0) ? rc : lc;
        const bool was_grabbing = quad_pose.grabbing;
        const bool want_grab = !use_projection_6dof &&
                               (was_grabbing ? (ctl.grip_val >= 0.40f) : (ctl.grip_val > 0.65f));
        if (touch_active && want_grab && ctl.ray_valid) {
          if (!was_grabbing) {
            pulse_haptic(session, active_hand, 18000000LL, 0.28f, 120.0f);
            cursor_smoother.reset();
          }
          panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
          panel_input.push_touch(stick_scroller.release_if_active());
          const auto& rp = ctl.pose.position;
          const auto& rq = ctl.pose.orientation;
          const auto& hp = head_pose.position;
          quad_pose.update_grab(rp.x, rp.y, rp.z, rq.x, rq.y, rq.z, rq.w,
                                hp.x, hp.y, hp.z, head_valid, ctl.stick_y, dt);
        } else {
          quad_pose.end_grab();
        }

        if (allow_controls && touch_active && !quad_pose.grabbing) {
          const float max_trig = std::max(rc.trigger_val, lc.trigger_val);
          if (snapshot.visual != idroid_vr::SplashVisual::Active) {
            cursor_smoother.reset();
            panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
            panel_input.push_touch(stick_scroller.release_if_active());
            if (max_trig > 0.65f && !skip_pressed) {
              trigger_skip = true;
              skip_pressed = true;
            }
            if (max_trig < 0.35f) skip_pressed = false;
          } else {
            const int src_id = (active_hand == 0) ? 1 : 2;
            if (last_input_source != src_id) {
              panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
              cursor_smoother.reset();
              last_input_source = src_id;
              LOGI("Input source -> %s Touch controller", active_hand == 0 ? "Right" : "Left");
            }

            const bool home_now = !exit_chord && (rc.home_down || lc.home_down);
            if (home_now && !last_home) {
              pulse_haptic(session, rc.home_down ? 0 : 1, 20000000LL, 0.35f, 160.0f);
              panel_input.push_home();
            }
            last_home = home_now;

            float sm_x = ctl.px;
            float sm_y = ctl.py;
            if (ctl.inside_quad || (touch_tracker.is_down && ctl.plane_ok)) {
              cursor_smoother.update(ctl.px, ctl.py, sm_x, sm_y);
              x = std::clamp(static_cast<int>(std::lround(sm_x)), 0, static_cast<int>(kQuadWidth) - 1);
              y = std::clamp(static_cast<int>(std::lround(sm_y)), 0, static_cast<int>(kQuadHeight) - 1);
            } else {
              cursor_smoother.reset();
            }

            const bool trig_held = touch_tracker.is_down ? (ctl.trigger_val >= 0.35f)
                                                         : (ctl.trigger_val > 0.55f);
            pointer_pressed = trig_held && (ctl.inside_quad || touch_tracker.is_down);
            if (pointer_pressed) {
              panel_input.push_touch(stick_scroller.release_if_active());
            }
            const bool allow_point = touch_tracker.is_down ? ctl.plane_ok : ctl.inside_quad;
            const auto tev = touch_tracker.update(trig_held, allow_point, sm_x, sm_y,
                                                  kQuadWidth, kQuadHeight, 1.0f);
            if (tev.action == idroid_vr::TouchAction::Down) {
              pulse_haptic(session, active_hand, 12000000LL, 0.22f, 180.0f);
            }
            panel_input.push_touch(tev);

            if (!touch_tracker.is_down && ctl.stick_active) {
              const float anchor_u = ctl.inside_quad ? (sm_x / static_cast<float>(kQuadWidth)) : 0.5f;
              const float anchor_v = ctl.inside_quad ? (sm_y / static_cast<float>(kQuadHeight)) : 0.5f;
              panel_input.push_touch(stick_scroller.update(
                  true, ctl.stick_x, ctl.stick_y, anchor_u, anchor_v, now_ms));
            } else if (!touch_tracker.is_down) {
              panel_input.push_touch(stick_scroller.release_if_active());
            }
          }
        }
      }
    }

    hand_bits = rh.tracked | (lh.tracked << 1);
    aim_bits = rh.aim_valid | (lh.aim_valid << 1);
    fallback_bits = rh.fallback | (lh.fallback << 1);
    // Observe both hands even when one already owns the gesture. An overlapping
    // pinch must not become a fresh press when the first hand lets go.
    const bool allow_hands = allow_controls && !touch_active;
    const bool right_press = right_latch.observe(allow_hands && rh.hit, rh.index_pinching,
                                                 rh.index_strength, now_ms);
    const bool left_press = left_latch.observe(allow_hands && lh.hit, lh.index_pinching,
                                               lh.index_strength, now_ms);
    // Keep one hand in control throughout a far-field pinch, or allow dual-hand
    // near-field direct finger touch (for direct virtual keyboard typing & UI taps).
    if (allow_controls && !touch_active &&
        (hand_profile || right_hand != XR_NULL_HANDLE || left_hand != XR_NULL_HANDLE)) {
      quad_pose.end_grab();
      panel_input.push_touch(stick_scroller.release_if_active());

      bool handled_direct = false;
      if (snapshot.visual == idroid_vr::SplashVisual::Active && !hand_edges.select_held) {
        const HandSample* hs[2] = {&rh, &lh};
        idroid_vr::TouchEvent dev[2]{};
        for (int s = 0; s < 2; ++s) {
          const bool pinch_now = hs[s]->index_pinching || hs[s]->index_strength > 0.45f;
          const bool probe_ok = hs[s]->tracked && hs[s]->direct_valid &&
                                !hs[s]->system_gesture && !hs[s]->menu_pressed;
          dev[s] = direct_poke[s].update(probe_ok, pinch_now, hs[s]->direct_u, hs[s]->direct_v,
                                         hs[s]->direct_dist, kQuadWidth, kQuadHeight, now_ms);
        }
        direct_bits = (direct_poke[0].active ? 1 : 0) | (direct_poke[1].active ? 2 : 0);
        if (direct_bits != 0 || dev[0].action != idroid_vr::TouchAction::None ||
            dev[1].action != idroid_vr::TouchAction::None) {
          handled_direct = true;
          if (!direct_mode) {
            panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
            pinch_pointer.reset();
            selected_pointer = -1;
            hand_edges.update_select(false, false, 0.0f);
            cursor_smoother.reset();
            direct_mode = true;
            if (last_input_source != 5) {
              last_input_source = 5;
              LOGI("Input source -> Quest 3 Direct Finger Touch");
            }
          }
          for (int s = 0; s < 2; ++s) {
            if (dev[s].action == idroid_vr::TouchAction::Up) {
              ++direct_tap_count;
              if (dev[s].was_drag) ++drag_count; else ++tap_count;
            }
            panel_input.push_touch(dev[s]);
          }
          // Order primary cursor dot by whichever fingertip is pressing or closest to the panel.
          int first = -1, second = -1;
          if (direct_poke[0].active && direct_poke[1].active) {
            const bool left_pri = (direct_poke[1].pressed && !direct_poke[0].pressed) ||
                                  (direct_poke[1].pressed == direct_poke[0].pressed &&
                                   direct_poke[1].dist < direct_poke[0].dist);
            first = left_pri ? 1 : 0;
            second = 1 - first;
          } else if (direct_poke[0].active) {
            first = 0;
          } else if (direct_poke[1].active) {
            first = 1;
          }
          if (first >= 0) {
            x = std::clamp(int(std::lround(direct_poke[first].px)), 0, int(kQuadWidth) - 1);
            y = std::clamp(int(std::lround(direct_poke[first].py)), 0, int(kQuadHeight) - 1);
            pointer_pressed = direct_poke[first].pressed;
            direct_prox[0] = direct_poke[first].proximity;
            selected_pointer = first;
          }
          if (second >= 0) {
            x2 = std::clamp(int(std::lround(direct_poke[second].px)), 0, int(kQuadWidth) - 1);
            y2 = std::clamp(int(std::lround(direct_poke[second].py)), 0, int(kQuadHeight) - 1);
            pointer2_pressed = direct_poke[second].pressed;
            direct_prox[1] = direct_poke[second].proximity;
          }
        } else if (direct_mode) {
          direct_mode = false;
        }
      } else if (direct_mode || direct_poke[0].active || direct_poke[1].active) {
        release_direct_touches();
      }

      if (!handled_direct) {
      const int owner = choice.choose(rh.hit || (hand_edges.select_held && rh.plane_valid),
          lh.hit || (hand_edges.select_held && lh.plane_valid),
          right_press, left_press,
          hand_edges.select_held, now_ms);
      if (owner != selected_pointer) pinch_pointer.reset();
      selected_pointer = owner;
      const HandSample* primary = owner == 0 ? &rh : owner == 1 ? &lh : nullptr;
      const bool occluded = primary && !primary->plane_valid && hand_edges.select_held &&
                            !primary->system_gesture && !primary->menu_pressed;
      const bool fresh_press = owner == 0 ? right_press : owner == 1 && left_press;
      const bool primary_pinch_ok = primary && !primary->system_gesture && !primary->menu_pressed &&
                                    (hand_edges.select_held || fresh_press);
      const bool select_edge = hand_edges.update_select(
          primary_pinch_ok, primary_pinch_ok ? (occluded || primary->index_pinching) : false,
          primary_pinch_ok ? primary->index_strength : 0.0f);
      const bool pinch_held = hand_edges.select_held;
      if (select_edge) ++pinch_count;

      const bool menu_pressed = (lh.tracked && lh.menu_pressed) || (rh.tracked && rh.menu_pressed);
      const bool mid_pinch = (rh.tracked && rh.middle_pinching) || (lh.tracked && lh.middle_pinching);
      const float mid_strength = std::max(rh.tracked ? rh.middle_strength : 0.0f,
                                          lh.tracked ? lh.middle_strength : 0.0f);
      const float idx_strength = std::max(rh.tracked ? rh.index_strength : 0.0f,
                                          lh.tracked ? lh.index_strength : 0.0f);
      const bool sys_gesture = (rh.tracked && rh.system_gesture) || (lh.tracked && lh.system_gesture);
      const bool home_edge =
          hand_edges.update_home(false, mid_pinch, mid_strength, idx_strength, sys_gesture || menu_pressed);

      if (snapshot.visual != idroid_vr::SplashVisual::Active) {
        cursor_smoother.reset();
        panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
        if (select_edge) trigger_skip = true;
      } else {
        if ((rh.tracked || lh.tracked) && last_input_source != 3) {
          panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
          cursor_smoother.reset();
          last_input_source = 3;
          LOGI("Input source -> Quest 3 Hand Tracking");
        }
        const bool point = primary && primary->hit;
        const bool releasing = !pinch_held && touch_tracker.is_down;
        if (!releasing) {
          float py = point ? primary->plane_y : 0;
          if (point && !touch_tracker.is_down && !primary->fallback)
            handle_hover = handle.snap(now_ms, primary->plane_x, py);
          if (select_edge) {
            handle_grab = handle_hover;
            if (handle_grab) ++handle_count;
          }
          pinch_pointer.update(now_ms, pinch_held, point,
              point ? primary->plane_x : 0, py,
              point && primary->base_valid, point ? primary->bx : 0, point ? primary->by : 0,
              kQuadWidth, kQuadHeight);
          if (handle_hover && pinch_pointer.visible) {
            pinch_pointer.y = py;
            pinch_pointer.start_y = py;
          }
        }
        if (pinch_pointer.visible) {
          x = std::clamp(int(std::lround(pinch_pointer.x)), 0, int(kQuadWidth)-1);
          y = std::clamp(int(std::lround(pinch_pointer.y)), 0, int(kQuadHeight)-1);
        }
        pointer_pressed = pinch_held && pinch_pointer.visible;
        const auto event = touch_tracker.update(pinch_held, pinch_pointer.visible && !releasing,
            pinch_pointer.x, pinch_pointer.y, kQuadWidth, kQuadHeight, 1.f);
        if (event.action == idroid_vr::TouchAction::Up) {
          if (event.was_drag) ++drag_count; else ++tap_count;
          pinch_pointer.end_capture();
        }
        panel_input.push_touch(event, handle_grab);
        if (home_edge) panel_input.push_home();
      }
      }
    } else if (touch_active) {
      release_direct_touches();
      pinch_pointer.reset();
      selected_pointer = -1;
      hand_edges.update_select(false, false, 0.0f);
      hand_edges.update_home(false, false, 0.0f, 0.0f, false);
    } else {
      release_direct_touches();
      pinch_pointer.reset();
      selected_pointer = -1;
      hand_edges = {};
      quad_pose.end_grab();
      cursor_smoother.reset();
      panel_input.push_touch(touch_tracker.release_if_down(kQuadWidth, kQuadHeight));
      panel_input.push_touch(stick_scroller.release_if_active());
    }

    // A visible head reticle when neither device can provide a ray. No
    // automatic guest clicks or data entry on tracking loss.
    if (allow_controls && !system_menu && head_valid && use_projection_6dof && x < 0 &&
        !touch_tracker.is_down && snapshot.visual == idroid_vr::SplashVisual::Active) {
      const auto& q = head_pose.orientation;
      const auto cam = camera_orientation();
      float u,v;
      if (idroid_vr::project_ray_to_view_frustum(0,0,0,q.x,q.y,q.z,q.w,0,0,0,
            cam.x,cam.y,cam.z,cam.w,1.f,idroid_vr::kVisionOsTanH,idroid_vr::kVisionOsTanV,u,v)
          && u >= 0 && u < 1 && v >= 0 && v < 1) {
        x = int(u * kQuadWidth); y = int(v * kQuadHeight);
        last_input_source = 4;
      }
    }
    const auto prev_visual = snapshot.visual;
    snapshot = boot.update(now_ms, panel_flag, display_connected, frame_count, trigger_skip);
    // The moment the loading splash finishes, snap the 6DoF origin to the user's CURRENT
    // head position and facing direction so walking or shifting during boot never leaves
    // the visionOS Home Screen off to the side or far away.
    if (prev_visual == idroid_vr::SplashVisual::Showing &&
        snapshot.visual != idroid_vr::SplashVisual::Showing && head_valid) {
      const auto& hp = head_pose.position;
      const auto& hq = head_pose.orientation;
      quad_pose.recenter_to_head(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w);
      head_ref.recenter(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w);
      cursor_smoother.reset();
      LOGI("Recentered visionOS 6DoF origin at Home reveal (yaw=%.1f deg)",
           head_ref.orig_yaw * 57.29578f);
    }
    {
      std::lock_guard<std::mutex> lk(g_splash.mu);
      g_splash.snapshot = snapshot;
    }

    // Stream live 6DoF relative head pose + independent 3D gaze hover ray (driven by the active
    // hand/controller pointer or head look direction) to ikernel's shared XR pose page.
    // While the boot splash is still showing, keep guest HMD+gaze locked at canonical origin
    // (0,0,0, identity) so SurfBoard's initial Home reveal always renders cleanly dead-center
    // for AutoHomeProbe regardless of how much the user moves their head during loading.
    if (use_projection_6dof && (display_connected || frame_count > 0 || has_test_pose || has_test_gaze)) {
      if (snapshot.visual == idroid_vr::SplashVisual::Showing && !has_test_pose && !has_test_gaze) {
        if (tick % 15 == 0) {
          panel_input.push_head_pose(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1u);
        }
      } else {
        float hmd_px = 0.0f, hmd_py = 0.0f, hmd_pz = 0.0f;
        float hmd_qx = 0.0f, hmd_qy = 0.0f, hmd_qz = 0.0f, hmd_qw = 1.0f;
        float rel_qx = 0.0f, rel_qy = 0.0f, rel_qz = 0.0f, rel_qw = 1.0f;
        bool have_hmd = false;
        if (has_test_pose) {
          hmd_px = test_pose_pos[0];
          hmd_py = test_pose_pos[1];
          hmd_pz = test_pose_pos[2];
          hmd_qx = rel_qx = test_pose_quat[0];
          hmd_qy = rel_qy = test_pose_quat[1];
          hmd_qz = rel_qz = test_pose_quat[2];
          hmd_qw = rel_qw = test_pose_quat[3];
          have_hmd = true;
          // Keep legacy synced HMD+gaze semantics when only test-head-pose.txt is active.
          panel_input.push_head_pose(hmd_px, hmd_py, hmd_pz, hmd_qx, hmd_qy, hmd_qz, hmd_qw,
                                     has_test_gaze ? 5u : 1u);
        } else if (head_valid) {
          const auto& hp = head_pose.position;
          const auto& hq = head_pose.orientation;
          head_ref.world_to_relative(hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w,
                                     hmd_px, hmd_py, hmd_pz, rel_qx, rel_qy, rel_qz, rel_qw);
          if (!comfort) {
            hmd_qx = rel_qx;
            hmd_qy = rel_qy;
            hmd_qz = rel_qz;
            hmd_qw = rel_qw;
          }
          have_hmd = true;
          panel_input.push_head_pose(hmd_px, hmd_py, hmd_pz, hmd_qx, hmd_qy, hmd_qz, hmd_qw, 5u);
        }

        if (has_test_gaze) {
          if (test_gaze_uv_mode) {
            float gqx = 0.0f, gqy = 0.0f, gqz = 0.0f, gqw = 1.0f;
            idroid_vr::gaze_quat_for_uv(test_gaze_uv[0], test_gaze_uv[1],
                                        hmd_qx, hmd_qy, hmd_qz, hmd_qw,
                                        idroid_vr::kVisionOsTanH, idroid_vr::kVisionOsTanV,
                                        gqx, gqy, gqz, gqw);
            panel_input.push_gaze_pose(hmd_px, hmd_py, hmd_pz, gqx, gqy, gqz, gqw);
          } else {
            panel_input.push_gaze_pose(test_gaze_pos[0], test_gaze_pos[1], test_gaze_pos[2],
                                       test_gaze_quat[0], test_gaze_quat[1], test_gaze_quat[2],
                                       test_gaze_quat[3]);
          }
        } else if (have_hmd && !has_test_pose) {
          if (x >= 0 && y >= 0 && x < static_cast<int>(kQuadWidth) && y < static_cast<int>(kQuadHeight)) {
            const float gu = (static_cast<float>(x) + 0.5f) / static_cast<float>(kQuadWidth);
            const float gv = (static_cast<float>(y) + 0.5f) / static_cast<float>(kQuadHeight);
            float gqx = 0.0f, gqy = 0.0f, gqz = 0.0f, gqw = 1.0f;
            idroid_vr::gaze_quat_for_uv(gu, gv, hmd_qx, hmd_qy, hmd_qz, hmd_qw,
                                        idroid_vr::kVisionOsTanH, idroid_vr::kVisionOsTanV,
                                        gqx, gqy, gqz, gqw);
            panel_input.push_gaze_pose(hmd_px, hmd_py, hmd_pz, gqx, gqy, gqz, gqw);
          } else {
            panel_input.push_gaze_pose(hmd_px, hmd_py, hmd_pz, rel_qx, rel_qy, rel_qz, rel_qw);
          }
        }
      }
    }
  }

  bool upload_splash(float alpha) {
    if (!splash_staging.buffer) {
      if (!splash_staging.allocate(splash_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return false;
      uploaded_splash_version = 0;
      uploaded_splash_alpha = -1.0f;
    }
    std::lock_guard<std::mutex> lk(g_splash.mu);
    if (g_splash.rgba.size() != splash_bytes) return false;
    if (uploaded_splash_version == g_splash.version &&
        fabsf(uploaded_splash_alpha - alpha) < 0.002f) {
      return true;
    }
    void* ptr = nullptr;
    if (vkMapMemory(g_vk_device, splash_staging.memory, 0, splash_bytes, 0, &ptr) != VK_SUCCESS) {
      return false;
    }
    idroid_vr::scale_premul_rgba(g_splash.rgba.data(), static_cast<uint8_t*>(ptr), splash_bytes, alpha);
    vkUnmapMemory(g_vk_device, splash_staging.memory);
    uploaded_splash_version = g_splash.version;
    uploaded_splash_alpha = alpha;
    return true;
  }

  void copy_splash_to(VkImage dst, int32_t offset_x, int32_t offset_y, float alpha) {
    if (!upload_splash(alpha)) return;
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.bufferRowLength = idroid_vr::kSplashWidth;
    copy.imageOffset = {offset_x, offset_y, 0};
    copy.imageExtent = {idroid_vr::kSplashWidth, idroid_vr::kSplashHeight, 1};
    copy_to_image_barrier(g_vk_cmd);
    vkCmdCopyBufferToImage(g_vk_cmd, splash_staging.buffer, dst,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
  }
};

// Lightweight boot-only Home Screen probe: checks a 640x360 center crop once per ~1s while
// showing the boot logo so gpu-host never needs IDROID_TEST_READBACK=1 during normal use.
// Freed completely as soon as the Home Screen becomes active.
// Non-blocking promotion from pending (Turnip in-flight) -> ready (GPU complete).
// Never blocks xrEndFrame or wipes the swapchain if the newest frame's fence is still busy.
bool promote_ready_frame_locked(int& out_ack_fd, uint32_t& out_ack_seq, bool& out_has_ack) {
  out_ack_fd = -1;
  out_ack_seq = 0;
  out_has_ack = false;
  if (g_disp.pending_idx >= 0) {
    bool signaled = true;
    if (g_disp.pending_acquire_fence >= 0) {
      pollfd fp{g_disp.pending_acquire_fence, POLLIN, 0};
      int r;
      do { r = poll(&fp, 1, 0); } while (r < 0 && errno == EINTR);
      signaled = (r == 1 && (fp.revents & POLLIN));
    }
    if (signaled) {
      if (g_disp.pending_acquire_fence >= 0) {
        close(g_disp.pending_acquire_fence);
        g_disp.pending_acquire_fence = -1;
      }
      if (g_disp.ready_idx >= 0 && g_disp.ready_seq != g_disp.pending_seq) {
        out_ack_fd = g_disp.client_fd;
        out_ack_seq = g_disp.ready_seq;
        out_has_ack = true;
      }
      g_disp.ready_idx = g_disp.pending_idx;
      g_disp.ready_seq = g_disp.pending_seq;
      g_disp.pending_idx = -1;
      g_disp.pending_seq = 0;
    }
  }
  return g_disp.ready_idx >= 0;
}

struct AutoHomeProbe {
  static constexpr int32_t kOffsetX = (kQuadWidth - 1024) / 2;
  static constexpr int32_t kOffsetY = (kQuadHeight - 768) / 2;
  static constexpr uint32_t kWidth = 1024;
  static constexpr uint32_t kHeight = 768;
  static constexpr size_t kBytes = static_cast<size_t>(kWidth) * kHeight * 4;
  static constexpr int kColorThreshold = 120;

  QuadReadback staging;
  int consecutive_hits = 0;
  int last_colored = 0;
  int home_nudges = 0;
  int64_t last_nudge_ms = 0;

  void release_buffer() { staging.reset(); }
  void reset_state() {
    consecutive_hits = 0;
    last_colored = 0;
    home_nudges = 0;
    last_nudge_ms = 0;
    staging.reset();
  }

  void probe(PreviewControls& controls) {
    if (!staging.buffer && !staging.allocate(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return;

    uint64_t frame_count = 0;
    bool copied = false;
    int ack_fd = -1;
    uint32_t ack_seq = 0;
    bool has_ack = false;
    VkImage src_image = VK_NULL_HANDLE;
    {
      std::lock_guard<std::mutex> lk(g_disp.mu);
      if (!promote_ready_frame_locked(ack_fd, ack_seq, has_ack)) return;
      frame_count = g_disp.frame_count;
      ImportedBuffer& src = g_disp.buffers[g_disp.ready_idx];
      if (!ensure_imported_vk(src) || src.image == VK_NULL_HANDLE) return;
      if (src.width < static_cast<uint32_t>(kOffsetX) + kWidth ||
          src.height < static_cast<uint32_t>(kOffsetY) + kHeight) {
        return;
      }
      src_image = src.image;
    }
    if (has_ack) send_released_ack(ack_fd, ack_seq);
    if (src_image == VK_NULL_HANDLE) return;

    vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
    vkResetFences(g_vk_device, 1, &g_vk_fence);
    vkResetCommandBuffer(g_vk_cmd, 0);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(g_vk_cmd, &bi);

    transition_image(g_vk_cmd, src_image, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {kOffsetX, kOffsetY, 0};
    region.imageExtent = {kWidth, kHeight, 1};
    vkCmdCopyImageToBuffer(g_vk_cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           staging.buffer, 1, &region);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(g_vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &barrier, 0, nullptr, 0, nullptr);
    vkEndCommandBuffer(g_vk_cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vk_cmd;
    if (vkQueueSubmit(g_vk_queue, 1, &si, g_vk_fence) == VK_SUCCESS) {
      vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
      copied = true;
    }
    flush_retired_vk();
    if (!copied) return;

    void* ptr = nullptr;
    if (vkMapMemory(g_vk_device, staging.memory, 0, kBytes, 0, &ptr) != VK_SUCCESS) return;
    const int colored =
        idroid_vr::count_colored_probe_samples(static_cast<const uint8_t*>(ptr), kWidth, kHeight, 4);
    vkUnmapMemory(g_vk_device, staging.memory);
    last_colored = colored;

    if (colored >= kColorThreshold) {
      ++consecutive_hits;
      if (consecutive_hits >= 2) {
        LOGI("Auto-detected visionOS Home Screen (colored_samples=%d frame=%llu)", colored,
             static_cast<unsigned long long>(frame_count));
        controls.mark_active_flag();
        staging.reset();
      }
      return;
    }
    consecutive_hits = 0;

    // If SurfBoard is streaming live frames but Home View did not auto-reveal (e.g., head shifted
    // during early boot), nudge the Home button gently so Home View always appears cleanly.
    const int64_t now_ms = monotonic_ms();
    if (frame_count >= 1500 && home_nudges < 3 && (last_nudge_ms == 0 || now_ms - last_nudge_ms >= 6000)) {
      ++home_nudges;
      last_nudge_ms = now_ms;
      LOGI("Home Screen still empty at frame=%llu (colored=%d); nudging Home key (#%d)",
           static_cast<unsigned long long>(frame_count), colored, home_nudges);
      controls.panel_input.push_home();
    } else if (frame_count >= 3000) {
      // Never leave the user permanently stuck on the 94% loading bar once live frames are flowing.
      LOGW("Boot splash timeout fallback at frame=%llu (colored=%d); forcing Active + Home",
           static_cast<unsigned long long>(frame_count), colored);
      controls.panel_input.push_home();
      controls.mark_active_flag();
      staging.reset();
    }
  }
};

bool upload_rgba_swapchain_once(XrSwapchain swapchain,
                                const std::vector<XrSwapchainImageVulkan2KHR>& imgs,
                                const uint8_t* rgba, uint32_t width, uint32_t height) {
  if (swapchain == XR_NULL_HANDLE || imgs.empty() || !rgba || width == 0 || height == 0) return false;
  const size_t total_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  QuadReadback staging;
  if (!staging.allocate(total_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return false;
  void* ptr = nullptr;
  if (vkMapMemory(g_vk_device, staging.memory, 0, total_bytes, 0, &ptr) != VK_SUCCESS) return false;
  memcpy(ptr, rgba, total_bytes);
  vkUnmapMemory(g_vk_device, staging.memory);

  uint32_t idx = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (XR_FAILED(xrAcquireSwapchainImage(swapchain, &ai, &idx))) return false;
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  bool uploaded = false;
  if (XR_SUCCEEDED(xrWaitSwapchainImage(swapchain, &wi)) && idx < imgs.size()) {
    vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
    vkResetFences(g_vk_device, 1, &g_vk_fence);
    vkResetCommandBuffer(g_vk_cmd, 0);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(g_vk_cmd, &bi);

    VkImage dst = imgs[idx].image;
    transition_image(g_vk_cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.bufferRowLength = width;
    copy.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(g_vk_cmd, staging.buffer, dst,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    transition_image(g_vk_cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    vkEndCommandBuffer(g_vk_cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vk_cmd;
    if (vkQueueSubmit(g_vk_queue, 1, &si, g_vk_fence) == VK_SUCCESS) {
      vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
      uploaded = true;
    }
  }
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(swapchain, &ri);
  return uploaded;
}

bool upload_dot_swapchain_once(XrSwapchain dot_swapchain,
                               const std::vector<XrSwapchainImageVulkan2KHR>& dot_imgs) {
  std::vector<uint8_t> copy_rgba(sizeof(g_splash.dot_rgba));
  {
    std::lock_guard<std::mutex> lk(g_splash.mu);
    if (!g_splash.dot_ready) return false;
    memcpy(copy_rgba.data(), g_splash.dot_rgba, copy_rgba.size());
  }
  return upload_rgba_swapchain_once(dot_swapchain, dot_imgs, copy_rgba.data(),
                                    static_cast<uint32_t>(idroid_vr::kAtlasWidth),
                                    static_cast<uint32_t>(idroid_vr::kAtlasHeight));
}

bool upload_backdrop_swapchain_once(XrSwapchain backdrop_swapchain,
                                    const std::vector<XrSwapchainImageVulkan2KHR>& backdrop_imgs) {
  std::vector<uint8_t> rgba(static_cast<size_t>(idroid_vr::kBackdropSize) *
                            static_cast<size_t>(idroid_vr::kBackdropSize) * 4);
  idroid_vr::fill_dark_backdrop_rgba(rgba.data(), idroid_vr::kBackdropSize);
  return upload_rgba_swapchain_once(backdrop_swapchain, backdrop_imgs, rgba.data(),
                                    static_cast<uint32_t>(idroid_vr::kBackdropSize),
                                    static_cast<uint32_t>(idroid_vr::kBackdropSize));
}

void render_splash_layer_frame(PreviewControls& controls, VkImage splash_image, float alpha) {
  vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
  vkResetFences(g_vk_device, 1, &g_vk_fence);
  vkResetCommandBuffer(g_vk_cmd, 0);

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(g_vk_cmd, &bi);

  transition_image(g_vk_cmd, splash_image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  controls.copy_splash_to(splash_image, 0, 0, alpha);
  transition_image(g_vk_cmd, splash_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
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

void render_quad_frame(PreviewControls& controls, VkImage dst_image, VkFormat dst_fmt,
                       uint32_t dst_w, uint32_t dst_h, uint64_t tick, bool& logged_copy_mode,
                       int& source_idx, uint32_t& source_seq) {
  const bool showing_splash = (controls.snapshot.visual == idroid_vr::SplashVisual::Showing);

  vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
  vkResetFences(g_vk_device, 1, &g_vk_fence);
  vkResetCommandBuffer(g_vk_cmd, 0);

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(g_vk_cmd, &bi);

  transition_image(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT);

  bool copied = false;
  // Snapshot imported VkImage under brief lock; retired VkImages are only destroyed in
  // flush_retired_vk() after g_vk_fence signals, so display_link_thread never blocks on GPU wait.
  VkImage src_image = VK_NULL_HANDLE;
  uint32_t src_w = 0, src_h = 0;
  VkFormat src_fmt = VK_FORMAT_UNDEFINED;
  if (!showing_splash) {
    std::lock_guard<std::mutex> lk(g_disp.mu);
    source_idx = g_disp.ready_idx;
    source_seq = g_disp.ready_seq;
    if (source_idx >= 0) {
      ImportedBuffer& src = g_disp.buffers[source_idx];
      if (ensure_imported_vk(src) && src.image != VK_NULL_HANDLE) {
        src_image = src.image;
        src_w = src.width;
        src_h = src.height;
        src_fmt = src.format;
      }
    }
  }
  if (src_image != VK_NULL_HANDLE) {
    transition_image(g_vk_cmd, src_image, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // The AHB already holds sRGB-encoded RGBA8 bytes (ADATASPACE_SRGB) while Vulkan imports it
    // as UNORM. vkCmdCopyImage copies raw sRGB bytes bit-for-bit into the SRGB swapchain without
    // applying a second linear->sRGB gamma encode (which vkCmdBlitImage UNORM->SRGB does).
    const bool rgba_pair =
        (src_fmt == VK_FORMAT_R8G8B8A8_UNORM || src_fmt == VK_FORMAT_R8G8B8A8_SRGB) &&
        (dst_fmt == VK_FORMAT_R8G8B8A8_UNORM || dst_fmt == VK_FORMAT_R8G8B8A8_SRGB);
    const bool bgra_pair =
        (src_fmt == VK_FORMAT_B8G8R8A8_UNORM || src_fmt == VK_FORMAT_B8G8R8A8_SRGB) &&
        (dst_fmt == VK_FORMAT_B8G8R8A8_UNORM || dst_fmt == VK_FORMAT_B8G8R8A8_SRGB);
    if (src_w == dst_w && src_h == dst_h && (rgba_pair || bgra_pair)) {
      if (!logged_copy_mode) {
        logged_copy_mode = true;
        LOGI("Using bit-exact vkCmdCopyImage for AHB (%ux%u fmt=%d -> dst fmt=%d)",
             src_w, src_h, static_cast<int>(src_fmt), static_cast<int>(dst_fmt));
      }
      VkImageCopy region{};
      region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.extent = {dst_w, dst_h, 1};
      vkCmdCopyImage(g_vk_cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
      if (!logged_copy_mode) {
        logged_copy_mode = true;
        LOGW("Falling back to vkCmdBlitImage for AHB (%ux%u fmt=%d -> %ux%u dst fmt=%d)",
             src_w, src_h, static_cast<int>(src_fmt), dst_w, dst_h,
             static_cast<int>(dst_fmt));
      }
      VkImageBlit blit{};
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.srcOffsets[1] = {static_cast<int32_t>(src_w), static_cast<int32_t>(src_h), 1};
      blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.dstOffsets[1] = {static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h), 1};
      vkCmdBlitImage(g_vk_cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    copied = true;
  }

  if (!copied) {
    // Transparent clear so Quest 3 Color Passthrough stays visible around the centered boot card.
    VkClearColorValue cc{};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &range);
  }

  if (showing_splash) {
    controls.copy_splash_to(dst_image, kSplashOffsetX, kSplashOffsetY, 1.0f);
  }

  QuadReadback capture;
  const bool readback = tick % 30 == 0 && capture.prepare();
  using Target = idroid_vr::HandleTarget;
  // Sample only a small area of the guest texture, before OpenXR overlays.
  // Share the existing transfer, submission and fence. Persistent map avoids map/unmap churn.
  auto& probe = controls.handle_pixels;
  bool inspect = copied && !readback && !controls.probe_failed && tick % 4 == 0 &&
                 controls.last_input_source == 3 && !controls.direct_mode &&
                 controls.x >= 0 && controls.y >= 0 && !controls.is_touching();
  const int left = std::clamp(controls.x - Target::width/2, 0, int(dst_w)-Target::width);
  const int top = std::clamp(controls.y - Target::height/2, 0, int(dst_h)-Target::height);
  if (inspect && !probe.buffer && !probe.allocate(Target::bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) {
    probe.reset();
    controls.probe_failed = true;
    inspect = false;
  }
  const bool transfer = readback || inspect;
  if (transfer) {
    transition_image(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {dst_w, dst_h, 1};
    if (inspect) {
      region.imageOffset = {left,top,0};
      region.imageExtent = {Target::width,Target::height,1};
    }
    vkCmdCopyImageToBuffer(g_vk_cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           inspect ? probe.buffer : capture.buffer, 1, &region);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(g_vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &barrier, 0, nullptr, 0, nullptr);
  }
  transition_image(g_vk_cmd, dst_image,
                   transfer ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   transfer ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

  vkEndCommandBuffer(g_vk_cmd);

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &g_vk_cmd;
  vkQueueSubmit(g_vk_queue, 1, &si, g_vk_fence);
  vkWaitForFences(g_vk_device, 1, &g_vk_fence, VK_TRUE, UINT64_MAX);
  flush_retired_vk();
  if (readback) capture.save();
  if (inspect) {
    if (probe.mapped) {
      controls.handle.inspect(static_cast<const uint8_t*>(probe.mapped), left, top, monotonic_ms());
    } else {
      controls.probe_failed = true;
    }
  }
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
  const bool has_cylinder = has_ext(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
  if (has_cylinder) enabled_exts.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
  const bool has_hand_tracking = has_ext(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
  const bool has_hand_aim = has_hand_tracking && has_ext(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
  const bool optical_only = has_hand_tracking && has_ext(XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME);
  const bool hand_profile = has_ext(XR_EXT_HAND_INTERACTION_EXTENSION_NAME);
  if (optical_only) enabled_exts.push_back(XR_EXT_HAND_TRACKING_DATA_SOURCE_EXTENSION_NAME);
  if (hand_profile) enabled_exts.push_back(XR_EXT_HAND_INTERACTION_EXTENSION_NAME);
  const bool has_perf_settings = has_ext(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
  const bool has_refresh_rate = has_ext(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  if (has_hand_tracking) enabled_exts.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
  if (has_hand_aim) enabled_exts.push_back(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
  if (has_perf_settings) enabled_exts.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
  if (has_refresh_rate) enabled_exts.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  LOGI("OpenXR extensions: total=%u, passthrough=%d, cylinder=%d, hand_tracking=%d, hand_aim=%d, perf=%d, refresh=%d",
       ext_count, want_passthrough ? 1 : 0, has_cylinder ? 1 : 0, has_hand_tracking ? 1 : 0,
       has_hand_aim ? 1 : 0, has_perf_settings ? 1 : 0, has_refresh_rate ? 1 : 0);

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

  XrSystemHandTrackingPropertiesEXT hand_props{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
  XrSystemProperties sys_props{XR_TYPE_SYSTEM_PROPERTIES, has_hand_tracking ? &hand_props : nullptr};
  xrGetSystemProperties(instance, sys_id, &sys_props);
  const bool want_hands = has_hand_tracking && hand_props.supportsHandTracking == XR_TRUE;
  LOGI("OpenXR System: %s (vendor=%u, supportsHandTracking=%d)", sys_props.systemName,
       sys_props.vendorId, want_hands ? 1 : 0);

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
  check_xr(xrCreateReferenceSpace(session, &rsci, &local_space), "xrCreateReferenceSpace(LOCAL)");

  XrReferenceSpaceCreateInfo vsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  vsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  vsci.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};
  XrSpace view_space = XR_NULL_HANDLE;
  check_xr(xrCreateReferenceSpace(session, &vsci, &view_space), "xrCreateReferenceSpace(VIEW)");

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
  swci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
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

  // Optional secondary swapchain used only during the 500ms cross-fade from boot splash to Home Screen.
  XrSwapchain splash_swapchain = XR_NULL_HANDLE;
  std::vector<XrSwapchainImageVulkan2KHR> splash_imgs;
  {
    XrSwapchainCreateInfo spci = swci;
    spci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                      XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    spci.width = idroid_vr::kSplashWidth;
    spci.height = idroid_vr::kSplashHeight;
    if (XR_SUCCEEDED(xrCreateSwapchain(session, &spci, &splash_swapchain))) {
      uint32_t sp_count = 0;
      xrEnumerateSwapchainImages(splash_swapchain, 0, &sp_count, nullptr);
      splash_imgs.assign(sp_count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
      xrEnumerateSwapchainImages(splash_swapchain, sp_count, &sp_count,
                                 reinterpret_cast<XrSwapchainImageBaseHeader*>(splash_imgs.data()));
      LOGI("OpenXR Splash Crossfade Swapchain ready: %ux%u images=%u",
           idroid_vr::kSplashWidth, idroid_vr::kSplashHeight, sp_count);
    } else {
      LOGW("Splash crossfade swapchain unavailable; using direct transition");
    }
  }

  // Dedicated hardware alpha-blended cursor swapchain (uploaded once, positioned per-frame as an
  // OpenXR quad layer so the cursor never punches a square hole into the UI texture).
  XrSwapchain dot_swapchain = XR_NULL_HANDLE;
  std::vector<XrSwapchainImageVulkan2KHR> dot_imgs;
  {
    XrSwapchainCreateInfo dot_ci = swci;
    dot_ci.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    dot_ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                        XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    dot_ci.width = idroid_vr::kAtlasWidth;
    dot_ci.height = idroid_vr::kAtlasHeight;
    XrResult dr = xrCreateSwapchain(session, &dot_ci, &dot_swapchain);
    if (XR_FAILED(dr)) {
      dot_ci.createFlags = 0;
      dr = xrCreateSwapchain(session, &dot_ci, &dot_swapchain);
    }
    if (XR_SUCCEEDED(dr) && dot_swapchain != XR_NULL_HANDLE) {
      uint32_t dot_count = 0;
      xrEnumerateSwapchainImages(dot_swapchain, 0, &dot_count, nullptr);
      dot_imgs.assign(dot_count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
      xrEnumerateSwapchainImages(dot_swapchain, dot_count, &dot_count,
                                 reinterpret_cast<XrSwapchainImageBaseHeader*>(dot_imgs.data()));
      LOGI("OpenXR Cursor Swapchain created: %dx%d images=%u",
           idroid_vr::kAtlasWidth, idroid_vr::kAtlasHeight, dot_count);
    } else {
      LOGW("OpenXR cursor swapchain unavailable; pointer cursor hidden");
    }
  }

  // Optional static dark glass backdrop behind the visionOS quad (toggled via thumbstick click).
  XrSwapchain backdrop_swapchain = XR_NULL_HANDLE;
  std::vector<XrSwapchainImageVulkan2KHR> backdrop_imgs;
  {
    XrSwapchainCreateInfo bd_ci = swci;
    bd_ci.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    bd_ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                       XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    bd_ci.width = idroid_vr::kBackdropSize;
    bd_ci.height = idroid_vr::kBackdropSize;
    XrResult br = xrCreateSwapchain(session, &bd_ci, &backdrop_swapchain);
    if (XR_FAILED(br)) {
      bd_ci.createFlags = 0;
      br = xrCreateSwapchain(session, &bd_ci, &backdrop_swapchain);
    }
    if (XR_SUCCEEDED(br) && backdrop_swapchain != XR_NULL_HANDLE) {
      uint32_t bd_count = 0;
      xrEnumerateSwapchainImages(backdrop_swapchain, 0, &bd_count, nullptr);
      backdrop_imgs.assign(bd_count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
      xrEnumerateSwapchainImages(backdrop_swapchain, bd_count, &bd_count,
                                 reinterpret_cast<XrSwapchainImageBaseHeader*>(backdrop_imgs.data()));
      LOGI("OpenXR Backdrop Swapchain created: %dx%d images=%u",
           idroid_vr::kBackdropSize, idroid_vr::kBackdropSize, bd_count);
    }
  }

  PFN_xrPerfSettingsSetPerformanceLevelEXT pfn_set_perf_level = nullptr;
  if (has_perf_settings) {
    xrGetInstanceProcAddr(instance, "xrPerfSettingsSetPerformanceLevelEXT",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_set_perf_level));
  }
  PFN_xrEnumerateDisplayRefreshRatesFB pfn_enum_rates = nullptr;
  PFN_xrRequestDisplayRefreshRateFB pfn_req_rate = nullptr;
  if (has_refresh_rate) {
    xrGetInstanceProcAddr(instance, "xrEnumerateDisplayRefreshRatesFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_enum_rates));
    xrGetInstanceProcAddr(instance, "xrRequestDisplayRefreshRateFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_req_rate));
  }
  float requested_refresh_hz = 0.0f;
  auto apply_perf_boost = [&]() {
    if (pfn_set_perf_level) {
      XrResult r_cpu = pfn_set_perf_level(session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT,
                                          XR_PERF_SETTINGS_LEVEL_BOOST_EXT);
      XrResult r_gpu = pfn_set_perf_level(session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT,
                                          XR_PERF_SETTINGS_LEVEL_BOOST_EXT);
      if (XR_FAILED(r_cpu)) {
        r_cpu = pfn_set_perf_level(session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT,
                                   XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
      }
      if (XR_FAILED(r_gpu)) {
        r_gpu = pfn_set_perf_level(session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT,
                                   XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
      }
      LOGI("XR_EXT_performance_settings applied (cpu=%d gpu=%d)",
           static_cast<int>(r_cpu), static_cast<int>(r_gpu));
    }
    if (pfn_enum_rates && pfn_req_rate) {
      uint32_t rate_count = 0;
      if (XR_SUCCEEDED(pfn_enum_rates(session, 0, &rate_count, nullptr)) && rate_count > 0) {
        std::vector<float> rates(rate_count, 0.0f);
        if (XR_SUCCEEDED(pfn_enum_rates(session, rate_count, &rate_count, rates.data()))) {
          float best = 0.0f;
          for (float r : rates) {
            if (r <= 90.5f && r > best) best = r;
          }
          if (best > 0.0f && XR_SUCCEEDED(pfn_req_rate(session, best))) {
            requested_refresh_hz = best;
            LOGI("XR_FB_display_refresh_rate requested %.1f Hz", best);
          }
        }
      }
    }
  };

  // 7. Main OpenXR frame loop
  PreviewControls controls;
  controls.optical_only = optical_only;
  controls.hand_profile = hand_profile;
  controls.init(instance, session, want_hands, has_hand_aim, has_cylinder);
  auto display_mode_label = [&]() -> const char* {
    if (controls.use_projection_6dof) return "6DoF Projection (XrCompositionLayerProjection)";
    if (controls.use_cylinder) return "Curved MR Cylinder (XR_KHR_composition_layer_cylinder)";
    return "Flat Quad";
  };
  LOGI("OpenXR display mode -> %s (%ux%u)", display_mode_label(), kQuadWidth, kQuadHeight);
  XrView located_views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
  bool has_located_views = false;
  XrSessionState session_state = XR_SESSION_STATE_UNKNOWN;
  XrViewStateFlags view_flags = 0;
  const char* submitted_layer = "none";
  auto write_xr_status = [&](const char* phase, XrResult end_res) {
    constexpr auto tmp = "/data/data/dev.visiondroid.vr/cache/xr-status.tmp";
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    constexpr float kRad2Deg = 57.2957795f;
    fprintf(f,
            "phase=%s\ndisplay_mode=%s\nprojection_6dof=%d\nswapchain=%ux%u\npassthrough=%d\n"
            "cylinder=%d\nhand_tracking=%d\nhand_aim=%d\nperf=%d\npose_sent=%llu\n"
            "visionos_fov_deg=%.2f,%.2f,%.2f,%.2f\n",
            phase, display_mode_label(), controls.use_projection_6dof ? 1 : 0,
            kQuadWidth, kQuadHeight, want_passthrough ? 1 : 0, has_cylinder ? 1 : 0,
            want_hands ? 1 : 0, has_hand_aim ? 1 : 0, has_perf_settings ? 1 : 0,
            static_cast<unsigned long long>(controls.panel_input.pose_sent_count()),
            -idroid_vr::kVisionOsHalfFovH * kRad2Deg, idroid_vr::kVisionOsHalfFovH * kRad2Deg,
            idroid_vr::kVisionOsHalfFovV * kRad2Deg, -idroid_vr::kVisionOsHalfFovV * kRad2Deg);
    fprintf(f, "hands=%d\naim=%d\njoint_fallback=%d\nsource=%d\nhand=%d\npointer=%d,%d\npinches=%llu\n",
            controls.hand_bits, controls.aim_bits, controls.fallback_bits, controls.last_input_source,
            controls.selected_pointer, controls.x, controls.y, (unsigned long long)controls.pinch_count);
    fprintf(f, "hand_profile=%d\nhand_actions=%d\ntaps=%llu\ndrags=%llu\n", controls.hand_profile,
            controls.action_bits, (unsigned long long)controls.tap_count, (unsigned long long)controls.drag_count);
    fprintf(f, "handle_hover=%d\nhandle_grabs=%llu\n", controls.handle_hover,
            (unsigned long long)controls.handle_count);
    fprintf(f, "direct_hands=%d\ndirect_taps=%llu\n", controls.direct_bits,
            (unsigned long long)controls.direct_tap_count);
    fprintf(f, "gaze_sent=%llu\ntest_gaze=%d\nrefresh_hz=%.1f\n",
            static_cast<unsigned long long>(controls.panel_input.gaze_sent_count()),
            controls.has_test_gaze ? 1 : 0, requested_refresh_hz);
    fprintf(f, "comfort=%d\n", controls.comfort && controls.use_projection_6dof);
    if (has_located_views) {
      fprintf(f,
              "eye0_fov_deg=%.2f,%.2f,%.2f,%.2f\neye1_fov_deg=%.2f,%.2f,%.2f,%.2f\n",
              located_views[0].fov.angleLeft * kRad2Deg, located_views[0].fov.angleRight * kRad2Deg,
              located_views[0].fov.angleUp * kRad2Deg, located_views[0].fov.angleDown * kRad2Deg,
              located_views[1].fov.angleLeft * kRad2Deg, located_views[1].fov.angleRight * kRad2Deg,
              located_views[1].fov.angleUp * kRad2Deg, located_views[1].fov.angleDown * kRad2Deg);
    }
    fprintf(f, "submitted_layer=%s\nsession_state=%d\nfocused=%d\nview_flags=%llu\n"
               "head_valid=%d\ntest_pose=%d\nguest_views=1\nxrEndFrame=%d\n",
            submitted_layer, static_cast<int>(session_state), session_state == XR_SESSION_STATE_FOCUSED,
            static_cast<unsigned long long>(view_flags), controls.last_head_valid,
            controls.has_test_pose, static_cast<int>(end_res));
    if (fclose(f) == 0) rename(tmp, "/data/data/dev.visiondroid.vr/cache/xr-status.txt");
  };
  write_xr_status("init", XR_SUCCESS);
  bool wrote_first_frame_status = false;
  const char* last_phase = "init";
  AutoHomeProbe auto_probe;
  bool session_running = false;
  bool dot_upload_attempted = false;
  bool dot_ready = false;
  bool backdrop_upload_attempted = false;
  bool backdrop_ready = false;
  bool quad_initialized = false;
  bool last_quad_was_splash = false;
  int last_quad_disp_idx = -1;
  uint32_t last_quad_seq = 0;
  uint64_t last_quad_splash_ver = 0;
  bool logged_copy_mode = false;
  idroid_vr::ExitHold exit_dwell, recenter_dwell, home_dwell;
  uint64_t tick = 0;
  while (g_running.load()) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance, &ev) == XR_SUCCESS) {
      if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
        session_state = sc->state;
        LOGI("XrSession state -> %d", static_cast<int>(sc->state));
        if (sc->state == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo sbi{XR_TYPE_SESSION_BEGIN_INFO};
          sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          if (check_xr(xrBeginSession(session, &sbi), "xrBeginSession")) {
            session_running = true;
            apply_perf_boost();
          }
        } else if (sc->state == XR_SESSION_STATE_FOCUSED) {
          apply_perf_boost();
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

    XrCompositionLayerProjection backdrop_proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView backdrop_proj_views[2] = {
        {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
        {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
    };
    XrCompositionLayerProjection proj_layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView proj_views[2] = {
        {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
        {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
    };
    XrCompositionLayerQuad backdrop_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR backdrop_cyl{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR cyl{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerQuad splash_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad recenter_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad home_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad exit_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad dot_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad dot_quad2{XR_TYPE_COMPOSITION_LAYER_QUAD};
    bool submitted_projection = false;
    submitted_layer = "none";
    has_located_views = false;
    view_flags = 0;
    if (fs.shouldRender) {
      if (dot_swapchain != XR_NULL_HANDLE && !dot_upload_attempted) {
        dot_upload_attempted = true;
        dot_ready = upload_dot_swapchain_once(dot_swapchain, dot_imgs);
        LOGI("OpenXR Cursor Swapchain uploaded=%d", dot_ready ? 1 : 0);
      }
      if (backdrop_swapchain != XR_NULL_HANDLE && !backdrop_upload_attempted) {
        backdrop_upload_attempted = true;
        backdrop_ready = upload_backdrop_swapchain_once(backdrop_swapchain, backdrop_imgs);
        LOGI("OpenXR Backdrop Swapchain uploaded=%d", backdrop_ready ? 1 : 0);
      }

      XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
      vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      vli.displayTime = fs.predictedDisplayTime;
      vli.space = local_space;
      XrViewState view_state{XR_TYPE_VIEW_STATE};
      uint32_t view_count = 0;
      const bool views_ok =
          XR_SUCCEEDED(xrLocateViews(session, &vli, &view_state, 2, &view_count, located_views)) &&
          view_count == 2 &&
          (view_state.viewStateFlags &
           (XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT)) ==
              (XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT);
      has_located_views = views_ok;
      view_flags = view_state.viewStateFlags;

      controls.focused = session_state == XR_SESSION_STATE_FOCUSED;
      controls.update(session, local_space, view_space, fs.predictedDisplayTime, tick);

      int cur_idx = -1;
      uint32_t cur_seq = 0;
      uint64_t cur_frames = 0;
      int ack_fd = -1;
      uint32_t ack_seq = 0;
      bool has_ack = false;
      {
        std::lock_guard<std::mutex> lk(g_disp.mu);
        promote_ready_frame_locked(ack_fd, ack_seq, has_ack);
        cur_idx = g_disp.ready_idx;
        cur_seq = g_disp.ready_seq;
        cur_frames = g_disp.frame_count;
      }
      if (has_ack) send_released_ack(ack_fd, ack_seq);
      uint64_t cur_splash_ver = 0;
      {
        std::lock_guard<std::mutex> lk(g_splash.mu);
        cur_splash_ver = g_splash.version;
      }

      if (cur_frames == 0) {
        auto_probe.reset_state();
        controls.auto_home_detected = false;
      } else if (controls.snapshot.visual != idroid_vr::SplashVisual::Showing) {
        auto_probe.release_buffer();
      } else if (controls.need_auto_home_probe(tick, cur_frames)) {
        auto_probe.probe(controls);
      }

      const bool showing_splash = (controls.snapshot.visual == idroid_vr::SplashVisual::Showing);
      const bool capture_due = (tick % 30 == 0) && QuadReadback::pending();
      bool need_quad_render =
          !quad_initialized || capture_due || (showing_splash != last_quad_was_splash);
      if (!need_quad_render) {
        if (showing_splash) {
          need_quad_render = (cur_splash_ver != last_quad_splash_ver);
        } else {
          need_quad_render =
              cur_idx >= 0 && ((cur_idx != last_quad_disp_idx) || (cur_seq != last_quad_seq));
        }
      }
      // Never wipe a live active frame to black if the guest hasn't delivered a ready frame yet.
      if (need_quad_render && quad_initialized && !showing_splash && !last_quad_was_splash && cur_idx < 0) {
        need_quad_render = false;
      }

      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wi.timeout = XR_INFINITE_DURATION;
      XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};

      if (need_quad_render) {
        uint32_t idx = 0;
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(quad_swapchain, &ai, &idx))) {
          if (XR_SUCCEEDED(xrWaitSwapchainImage(quad_swapchain, &wi))) {
            render_quad_frame(controls, sw_imgs[idx].image, static_cast<VkFormat>(chosen_fmt),
                              kQuadWidth, kQuadHeight, tick, logged_copy_mode, cur_idx, cur_seq);
            quad_initialized = true;
            last_quad_was_splash = showing_splash;
            last_quad_disp_idx = cur_idx;
            last_quad_seq = cur_seq;
            last_quad_splash_ver = cur_splash_ver;
          }
          xrReleaseSwapchainImage(quad_swapchain, &ri);
        }
      } else {
        flush_retired_vk();
      }

      if (quad_initialized) {
        float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
        controls.quad_pose.orientation_quat(qx, qy, qz, qw);
        const XrQuaternionf q_ori{qx, qy, qz, qw};
        const bool use_proj_now = controls.use_projection_6dof && !showing_splash && views_ok;

        if (use_proj_now) {
          submitted_layer = "projection";
          if (controls.backdrop_dim && backdrop_swapchain != XR_NULL_HANDLE && backdrop_ready &&
              controls.snapshot.visual == idroid_vr::SplashVisual::Active) {
            for (int eye = 0; eye < 2; ++eye) {
              backdrop_proj_views[eye].pose = located_views[eye].pose;
              backdrop_proj_views[eye].fov = located_views[eye].fov;
              backdrop_proj_views[eye].subImage.swapchain = backdrop_swapchain;
              backdrop_proj_views[eye].subImage.imageRect = {
                  {0, 0},
                  {idroid_vr::kBackdropSize, idroid_vr::kBackdropSize},
              };
              backdrop_proj_views[eye].subImage.imageArrayIndex = 0;
            }
            backdrop_proj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            backdrop_proj.space = local_space;
            backdrop_proj.viewCount = 2;
            backdrop_proj.views = backdrop_proj_views;
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&backdrop_proj));
          }

          const XrFovf visionos_fov{
              -idroid_vr::kVisionOsHalfFovH,
              idroid_vr::kVisionOsHalfFovH,
              idroid_vr::kVisionOsHalfFovV,
              -idroid_vr::kVisionOsHalfFovV,
          };
          for (int eye = 0; eye < 2; ++eye) {
            proj_views[eye].pose = located_views[eye].pose;
            if (controls.comfort)
              proj_views[eye].pose.orientation = controls.camera_orientation();
            proj_views[eye].fov = visionos_fov;
            proj_views[eye].subImage.swapchain = quad_swapchain;
            proj_views[eye].subImage.imageRect = {
                {0, 0},
                {static_cast<int32_t>(kQuadWidth), static_cast<int32_t>(kQuadHeight)},
            };
            proj_views[eye].subImage.imageArrayIndex = 0;
          }
          proj_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
          proj_layer.space = local_space;
          proj_layer.viewCount = 2;
          proj_layer.views = proj_views;
          layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj_layer));
          submitted_projection = true;
        } else if (controls.use_cylinder && !showing_splash) {
          submitted_layer = "cylinder";
          float ax = 0.0f, ay = 0.0f, az = 0.0f;
          controls.quad_pose.cylinder_axis_world(ax, ay, az);
          const float r = controls.quad_pose.cylinder_radius();
          const float theta = controls.quad_pose.cylinder_angle();

          if (controls.backdrop_dim && backdrop_swapchain != XR_NULL_HANDLE && backdrop_ready &&
              controls.snapshot.visual == idroid_vr::SplashVisual::Active) {
            backdrop_cyl.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            backdrop_cyl.space = local_space;
            backdrop_cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            backdrop_cyl.subImage.swapchain = backdrop_swapchain;
            backdrop_cyl.subImage.imageRect = {
                {0, 0},
                {idroid_vr::kBackdropSize, idroid_vr::kBackdropSize},
            };
            backdrop_cyl.subImage.imageArrayIndex = 0;
            backdrop_cyl.pose = {q_ori, {ax, ay, az}};
            backdrop_cyl.radius = r + idroid_vr::kCylinderBackOffset;
            backdrop_cyl.centralAngle = theta * 1.015f;
            backdrop_cyl.aspectRatio = kQuadAspect;
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&backdrop_cyl));
          }

          cyl.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
          cyl.space = local_space;
          cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
          cyl.subImage.swapchain = quad_swapchain;
          cyl.subImage.imageRect = {
              {0, 0},
              {static_cast<int32_t>(kQuadWidth), static_cast<int32_t>(kQuadHeight)},
          };
          cyl.subImage.imageArrayIndex = 0;
          cyl.pose = {q_ori, {ax, ay, az}};
          cyl.radius = r;
          cyl.centralAngle = theta;
          cyl.aspectRatio = kQuadAspect;
          layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cyl));
        } else {
          if (controls.backdrop_dim && backdrop_swapchain != XR_NULL_HANDLE && backdrop_ready &&
              controls.snapshot.visual == idroid_vr::SplashVisual::Active) {
            float bx = 0.0f, by = 0.0f, bz = 0.0f;
            controls.quad_pose.local_to_world(0.0f, 0.0f, idroid_vr::kBackdropBackOffset, bx, by, bz);
            backdrop_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            backdrop_quad.space = local_space;
            backdrop_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            backdrop_quad.subImage.swapchain = backdrop_swapchain;
            backdrop_quad.subImage.imageRect = {
                {0, 0},
                {idroid_vr::kBackdropSize, idroid_vr::kBackdropSize},
            };
            backdrop_quad.subImage.imageArrayIndex = 0;
            backdrop_quad.pose = {q_ori, {bx, by, bz}};
            backdrop_quad.size = {controls.quad_pose.width * 1.015f, controls.quad_pose.height * 1.015f};
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&backdrop_quad));
          }

          quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
          quad.space = local_space;
          quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
          quad.subImage.swapchain = quad_swapchain;
          quad.subImage.imageRect = {
              {0, 0},
              {static_cast<int32_t>(kQuadWidth), static_cast<int32_t>(kQuadHeight)},
          };
          quad.subImage.imageArrayIndex = 0;
          quad.pose = {q_ori, {controls.quad_pose.cx, controls.quad_pose.cy, controls.quad_pose.cz}};
          quad.size = {controls.quad_pose.width, controls.quad_pose.height};
          layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
          submitted_layer = showing_splash ? "splash" : "quad";
        }

        if (splash_swapchain != XR_NULL_HANDLE &&
            controls.snapshot.visual == idroid_vr::SplashVisual::Fading &&
            controls.snapshot.fade_alpha > 0.005f) {
          uint32_t sp_idx = 0;
          if (XR_SUCCEEDED(xrAcquireSwapchainImage(splash_swapchain, &ai, &sp_idx))) {
            if (XR_SUCCEEDED(xrWaitSwapchainImage(splash_swapchain, &wi))) {
              render_splash_layer_frame(controls, splash_imgs[sp_idx].image, controls.snapshot.fade_alpha);
            }
            xrReleaseSwapchainImage(splash_swapchain, &ri);

            const float d = std::max(0.5f, controls.quad_pose.distance);
            const float z_ratio = (d - idroid_vr::kSplashFrontOffset) / d;
            const float surf_w = (!use_proj_now && controls.use_cylinder)
                                     ? (controls.quad_pose.cylinder_radius() *
                                        controls.quad_pose.cylinder_angle())
                                     : controls.quad_pose.width;
            const float surf_h = (!use_proj_now && controls.use_cylinder)
                                     ? controls.quad_pose.cylinder_height(kQuadAspect)
                                     : controls.quad_pose.height;
            const float splash_w =
                surf_w * static_cast<float>(idroid_vr::kSplashWidth) /
                static_cast<float>(kQuadWidth);
            const float splash_h =
                surf_h * static_cast<float>(idroid_vr::kSplashHeight) /
                static_cast<float>(kQuadHeight);
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;
            controls.quad_pose.local_to_world(0.0f, 0.0f, idroid_vr::kSplashFrontOffset, sx, sy, sz);
            splash_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            splash_quad.space = local_space;
            splash_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            splash_quad.subImage.swapchain = splash_swapchain;
            splash_quad.subImage.imageRect = {
                {0, 0},
                {static_cast<int32_t>(idroid_vr::kSplashWidth),
                 static_cast<int32_t>(idroid_vr::kSplashHeight)},
            };
            splash_quad.subImage.imageArrayIndex = 0;
            splash_quad.pose = {q_ori, {sx, sy, sz}};
            splash_quad.size = {splash_w * z_ratio, splash_h * z_ratio};
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&splash_quad));
          }
        }

        // Hands-free overhead spatial control bar (居中视野 / 返回主屏 / 退出到 Quest).
        // Hidden while looking straight ahead or down so visionOS stays uncluttered;
        // cleanly appears when glancing upward above ~9 degrees.
        if (dot_ready && controls.focused && controls.last_head_valid && controls.head_ref.initialized) {
          const float half = controls.head_ref.orig_yaw * .5f;
          const float sy = std::sin(half), cy = std::cos(half);
          const auto& pose = controls.last_head_pose;
          const auto& q = pose.orientation;
          float dx, dy, dz;
          idroid_vr::ray_forward_from_quat(q.x, q.y, q.z, q.w, dx, dy, dz);
          float lx, ly, lz;
          idroid_vr::quat_rotate_vec_inv(0, sy, 0, cy, dx, dy, dz, lx, ly, lz);
          const bool looking_up = (lz < -0.35f) && (ly > 0.16f * (-lz));
          const int64_t now_pill_ms = monotonic_ms();
          const bool free_dwell = looking_up && !controls.is_touching();
          const bool in_recenter = free_dwell && std::abs(lx + 0.25f * (-lz)) < 0.115f * (-lz) &&
                                   std::abs(ly - 0.34f * (-lz)) < 0.048f * (-lz);
          const bool in_home = free_dwell && std::abs(lx) < 0.115f * (-lz) &&
                               std::abs(ly - 0.34f * (-lz)) < 0.048f * (-lz);
          const bool in_exit = free_dwell && std::abs(lx - 0.25f * (-lz)) < 0.115f * (-lz) &&
                               std::abs(ly - 0.34f * (-lz)) < 0.048f * (-lz);
          if (recenter_dwell.update(in_recenter, now_pill_ms, 1200)) {
            const auto& hp = pose.position;
            controls.quad_pose.recenter_to_head(hp.x, hp.y, hp.z, q.x, q.y, q.z, q.w);
            controls.head_ref.recenter(hp.x, hp.y, hp.z, q.x, q.y, q.z, q.w);
            controls.cursor_smoother.reset();
            LOGI("Hands-free gaze dwell recentered visionOS 6DoF origin (yaw=%.1f deg)",
                 controls.head_ref.orig_yaw * 57.29578f);
          }
          if (home_dwell.update(in_home, now_pill_ms, 1200)) {
            controls.panel_input.push_home();
            LOGI("Hands-free gaze dwell triggered visionOS Home");
          }
          if (exit_dwell.update(in_exit, now_pill_ms, 2000)) {
            g_exit_requested.store(true);
          }
          if (looking_up) {
            const auto& h = pose.position;
            const float sin_y = 2.0f * sy * cy;
            const float cos_y = cy * cy - sy * sy;
            auto place_pill = [&](XrCompositionLayerQuad& ql, float x_off, int atlas_y, int step) {
              ql.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
              ql.space = local_space;
              ql.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
              ql.subImage.swapchain = dot_swapchain;
              ql.subImage.imageRect = {{0, atlas_y + step * idroid_vr::kPillHeight},
                                       {idroid_vr::kAtlasWidth, idroid_vr::kPillHeight}};
              ql.subImage.imageArrayIndex = 0;
              constexpr float d = 1.5f;
              const float wx = h.x + (x_off * d) * cos_y - d * sin_y;
              const float wy = h.y + 0.34f * d;
              const float wz = h.z - (x_off * d) * sin_y - d * cos_y;
              ql.pose = {{0, sy, 0, cy}, {wx, wy, wz}};
              ql.size = {0.32f, 0.08f};
              layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ql));
            };
            place_pill(recenter_quad, -0.25f, idroid_vr::kRecenterPillY, recenter_dwell.step);
            place_pill(home_quad, 0.0f, idroid_vr::kHomePillY, home_dwell.step);
            place_pill(exit_quad, 0.25f, idroid_vr::kExitPillY, exit_dwell.step);
          }
        } else {
          const int64_t now_pill_ms = monotonic_ms();
          recenter_dwell.update(false, now_pill_ms, 1200);
          home_dwell.update(false, now_pill_ms, 1200);
          exit_dwell.update(false, now_pill_ms, 2000);
        }
        if (dot_swapchain != XR_NULL_HANDLE && dot_ready && !controls.quad_pose.grabbing &&
            controls.snapshot.visual == idroid_vr::SplashVisual::Active) {
          auto emit_cursor = [&](XrCompositionLayerQuad& ql, int cx, int cy, bool pressed,
                                 bool is_direct, float prox, bool is_handle, int src) {
            if (cx < 0 || cy < 0 || cx >= static_cast<int>(kQuadWidth) || cy >= static_cast<int>(kQuadHeight)) {
              return;
            }
            float wx = 0.0f, wy = 0.0f, wz = idroid_vr::kDotPlaneZ;
            XrQuaternionf dot_ori = q_ori;
            if (use_proj_now && controls.last_head_valid) {
              const float du = (static_cast<float>(cx) + 0.5f) / static_cast<float>(kQuadWidth);
              const float dv = (static_cast<float>(cy) + 0.5f) / static_cast<float>(kQuadHeight);
              const auto& hp = controls.last_head_pose.position;
              const auto hq = controls.camera_orientation();
              idroid_vr::unproject_uv_to_view_dot(du, dv, hp.x, hp.y, hp.z, hq.x, hq.y, hq.z, hq.w,
                                                  idroid_vr::kSpatialDotDistance,
                                                  idroid_vr::kVisionOsTanH, idroid_vr::kVisionOsTanV,
                                                  wx, wy, wz);
              dot_ori = hq;
            } else if (controls.use_cylinder) {
              float dot_yaw = controls.quad_pose.yaw;
              controls.quad_pose.pixel_to_cylinder_dot_world(cx, cy, kQuadWidth,
                                                             kQuadHeight, wx, wy, wz, dot_yaw);
              dot_ori = {0.0f, std::sin(dot_yaw * 0.5f), 0.0f, std::cos(dot_yaw * 0.5f)};
            } else {
              controls.quad_pose.pixel_to_dot_world(cx, cy, kQuadWidth, kQuadHeight, wx, wy, wz);
            }
            ql.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            ql.space = local_space;
            ql.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            ql.subImage.swapchain = dot_swapchain;
            if (is_direct) {
              if (pressed) {
                ql.subImage.imageRect = {{192, 0}, {idroid_vr::kDotSize, idroid_vr::kDotSize}};
                const float s = idroid_vr::kDotWorldPressedSize * 1.16f;
                ql.size = {s, s};
              } else {
                ql.subImage.imageRect = {{160, 0}, {idroid_vr::kDotSize, idroid_vr::kDotSize}};
                // Shrink proximity ring smoothly as fingertip nears the touch plane.
                const float scale = 1.45f - 0.53f * std::clamp(prox, 0.0f, 1.0f);
                const float s = idroid_vr::kDotWorldSize * scale;
                ql.size = {s, s};
              }
            } else if (pressed) {
              ql.subImage.imageRect = {{32, 0}, {idroid_vr::kDotSize, idroid_vr::kDotSize}};
              const float s = idroid_vr::kDotWorldPressedSize * 1.18f;
              ql.size = {s, s};
            } else if (is_handle) {
              ql.subImage.imageRect = {{64, 0}, {idroid_vr::kDotSize * 2, idroid_vr::kDotSize}};
              ql.size = {idroid_vr::kDotWorldSize * 2.15f, idroid_vr::kDotWorldSize * 1.08f};
            } else if (src == 4) {
              ql.subImage.imageRect = {{128, 0}, {idroid_vr::kDotSize, idroid_vr::kDotSize}};
              const float s = idroid_vr::kDotWorldSize * 0.72f;
              ql.size = {s, s};
            } else {
              ql.subImage.imageRect = {{0, 0}, {idroid_vr::kDotSize, idroid_vr::kDotSize}};
              const float s = idroid_vr::kDotWorldSize * 1.25f;
              ql.size = {s, s};
            }
            ql.subImage.imageArrayIndex = 0;
            ql.pose = {dot_ori, {wx, wy, wz}};
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ql));
          };
          const bool primary_pressed = controls.direct_mode ? controls.pointer_pressed : controls.is_touching();
          emit_cursor(dot_quad, controls.x, controls.y, primary_pressed, controls.direct_mode,
                      controls.direct_prox[0], controls.handle_hover, controls.last_input_source);
          if (controls.direct_mode && controls.x2 >= 0 && controls.y2 >= 0) {
            emit_cursor(dot_quad2, controls.x2, controls.y2, controls.pointer2_pressed, true,
                        controls.direct_prox[1], false, 5);
          }
        }
      }
      tick++;
    }

    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode =
        pt_layer != XR_NULL_HANDLE ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = static_cast<uint32_t>(layers.size());
    fei.layers = layers.data();
    XrResult end_res = xrEndFrame(session, &fei);
    check_xr(end_res, "xrEndFrame");
    if (submitted_projection && XR_FAILED(end_res)) {
      LOGE("6DoF XrCompositionLayerProjection failed (%d); falling back to Curved Cylinder",
           static_cast<int>(end_res));
      controls.use_projection_6dof = false;
      write_xr_status("projection_fallback", end_res);
    } else if (!wrote_first_frame_status && quad_initialized) {
      wrote_first_frame_status = true;
      write_xr_status("first_frame", end_res);
    } else if (fs.shouldRender && controls.snapshot.visual == idroid_vr::SplashVisual::Showing) {
      if (tick % 180 == 0) write_xr_status("loading_splash", end_res);
    } else if (fs.shouldRender && controls.snapshot.visual == idroid_vr::SplashVisual::Active) {
      const char* phase = XR_FAILED(end_res) ? "submit_error"
          : submitted_projection ? (controls.has_test_pose ? "test_projection"
              : controls.last_head_valid ? "active_6dof" : "waiting_for_head")
          : controls.use_projection_6dof ? "waiting_for_views" : "active_panel";
      if (strcmp(last_phase, phase) != 0 || tick % 120 == 0) {
        write_xr_status(phase, end_res);
        last_phase = phase;
      }
    }
  }

  // Cleanup: wait for GPU idle and release all OpenXR + Vulkan handles cleanly so
  // relaunching VrActivity within the same process never leaks resources or crashes.
  if (g_vk_device != VK_NULL_HANDLE) vkDeviceWaitIdle(g_vk_device);
  controls.release_direct_touches();
  {
    std::lock_guard<std::mutex> lk(g_disp.mu);
    for (int i = 0; i < kMaxBuffers; ++i) destroy_imported_vk(g_disp.buffers[i]);
  }
  flush_retired_vk();
  auto_probe.release_buffer();
  controls.handle_pixels.reset();
  controls.splash_staging.reset();
  controls.destroy_hands();
  for (auto space : controls.hand_space) if (space) xrDestroySpace(space);
  if (controls.ray_r) xrDestroySpace(controls.ray_r);
  if (controls.ray_l) xrDestroySpace(controls.ray_l);
  if (controls.actions) xrDestroyActionSet(controls.actions);
  if (backdrop_swapchain != XR_NULL_HANDLE) xrDestroySwapchain(backdrop_swapchain);
  if (dot_swapchain != XR_NULL_HANDLE) xrDestroySwapchain(dot_swapchain);
  if (splash_swapchain != XR_NULL_HANDLE) xrDestroySwapchain(splash_swapchain);
  xrDestroySwapchain(quad_swapchain);
  if (pt_layer != XR_NULL_HANDLE) {
    PFN_xrDestroyPassthroughLayerFB pfn_destroy_pt_layer = nullptr;
    xrGetInstanceProcAddr(instance, "xrDestroyPassthroughLayerFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_destroy_pt_layer));
    if (pfn_destroy_pt_layer) pfn_destroy_pt_layer(pt_layer);
  }
  if (passthrough != XR_NULL_HANDLE) {
    PFN_xrDestroyPassthroughFB pfn_destroy_pt = nullptr;
    xrGetInstanceProcAddr(instance, "xrDestroyPassthroughFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&pfn_destroy_pt));
    if (pfn_destroy_pt) pfn_destroy_pt(passthrough);
  }
  if (view_space != XR_NULL_HANDLE) xrDestroySpace(view_space);
  xrDestroySpace(local_space);
  xrDestroySession(session);
  xrDestroyInstance(instance);
  if (g_vk_device != VK_NULL_HANDLE) {
    if (g_vk_fence != VK_NULL_HANDLE) {
      vkDestroyFence(g_vk_device, g_vk_fence, nullptr);
      g_vk_fence = VK_NULL_HANDLE;
    }
    if (g_vk_cmd_pool != VK_NULL_HANDLE) {
      vkDestroyCommandPool(g_vk_device, g_vk_cmd_pool, nullptr);
      g_vk_cmd_pool = VK_NULL_HANDLE;
      g_vk_cmd = VK_NULL_HANDLE;
    }
    vkDestroyDevice(g_vk_device, nullptr);
    g_vk_device = VK_NULL_HANDLE;
    g_vk_queue = VK_NULL_HANDLE;
    g_pfn_get_ahb_props = nullptr;
  }
  if (g_vk_instance != VK_NULL_HANDLE) {
    vkDestroyInstance(g_vk_instance, nullptr);
    g_vk_instance = VK_NULL_HANDLE;
    g_vk_phys = VK_NULL_HANDLE;
  }
  g_vm->DetachCurrentThread();
  LOGI("OpenXR main thread exited cleanly");
  return nullptr;
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
  g_vm = vm;
  return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL Java_dev_visiondroid_vr_VrActivity_nativeStart(
    JNIEnv* env, jclass, jobject activity, jbyteArray initialSplash, jbyteArray dotPixels) {
  if (g_running.exchange(true)) return;
  g_exit_requested.store(false);
  {
    std::lock_guard<std::mutex> lk(g_splash.mu);
    constexpr size_t splash_bytes = idroid_vr::kSplashWidth * idroid_vr::kSplashHeight * 4;
    if (initialSplash && static_cast<size_t>(env->GetArrayLength(initialSplash)) == splash_bytes) {
      g_splash.rgba.resize(splash_bytes);
      env->GetByteArrayRegion(initialSplash, 0, static_cast<jsize>(splash_bytes),
                              reinterpret_cast<jbyte*>(g_splash.rgba.data()));
      g_splash.version++;
    }
    constexpr size_t dot_bytes = sizeof(g_splash.dot_rgba);
    if (dotPixels && static_cast<size_t>(env->GetArrayLength(dotPixels)) == dot_bytes) {
      env->GetByteArrayRegion(dotPixels, 0, static_cast<jsize>(dot_bytes),
                              reinterpret_cast<jbyte*>(g_splash.dot_rgba));
      g_splash.dot_ready = true;
    }
    g_splash.snapshot = idroid_vr::BootSnapshot{};
  }
  g_activity = env->NewGlobalRef(activity);
  g_disp_thread_started = pthread_create(&g_disp_thread, nullptr, display_link_thread, nullptr) == 0;
  g_xr_thread_started = pthread_create(&g_xr_thread, nullptr, xr_main_thread, nullptr) == 0;
}

extern "C" JNIEXPORT void JNICALL Java_dev_visiondroid_vr_VrActivity_nativeUpdateSplash(
    JNIEnv* env, jclass, jbyteArray splashPixels) {
  constexpr size_t splash_bytes = idroid_vr::kSplashWidth * idroid_vr::kSplashHeight * 4;
  if (!splashPixels || static_cast<size_t>(env->GetArrayLength(splashPixels)) != splash_bytes) return;
  std::lock_guard<std::mutex> lk(g_splash.mu);
  if (g_splash.rgba.size() != splash_bytes) g_splash.rgba.resize(splash_bytes);
  env->GetByteArrayRegion(splashPixels, 0, static_cast<jsize>(splash_bytes),
                          reinterpret_cast<jbyte*>(g_splash.rgba.data()));
  g_splash.version++;
}

extern "C" JNIEXPORT void JNICALL Java_dev_visiondroid_vr_VrActivity_nativeQueryBootState(
    JNIEnv* env, jclass, jintArray outState) {
  if (!outState || env->GetArrayLength(outState) < 6) return;
  idroid_vr::BootSnapshot snap{};
  {
    std::lock_guard<std::mutex> lk(g_splash.mu);
    snap = g_splash.snapshot;
  }
  jint vals[6] = {
      static_cast<jint>(snap.stage),
      static_cast<jint>(snap.percent),
      static_cast<jint>(snap.elapsed_sec),
      static_cast<jint>(snap.anim_elapsed_ms),
      snap.need_splash ? 1 : 0,
      g_exit_requested.load() ? 1 : 0,
  };
  env->SetIntArrayRegion(outState, 0, 6, vals);
}

extern "C" JNIEXPORT void JNICALL Java_dev_visiondroid_vr_VrActivity_nativeStop(JNIEnv* env, jclass) {
  g_running.store(false);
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
