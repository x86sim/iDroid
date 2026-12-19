// SPDX-License-Identifier: GPL-3.0-or-later
// x86sim: gpu-host on a Linux host keeps the GPU from powering down between frames, as x86sim's mtlvk does on Dozen
// (linux/mtlvk/src/keepalive.rs). Under WSL 2 (Mesa's Dozen, Direct3D 12 through the host's GPU paravirtualization)
// the GPU starts to power down about 50 ms after its queue goes idle and the transition takes about half a second:
// work submitted meanwhile waits for it and for the wake, so the first frames of every gesture took 150-500 ms there.
// With GPU_KEEPALIVE_MS set (the boot sets 10 on Dozen), a 4-byte fill is submitted every that many milliseconds,
// one in flight, on a small Vulkan device of the same GPU (MESA_VK_DEVICE_SELECT's): any process's submission keeps
// the GPU up. Vulkan is loaded at run time (libvulkan.so.1); without it, or without the variable, nothing happens.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <thread>
#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace {

struct Vk {
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkCreateInstance CreateInstance = nullptr;
  PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
  PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkCreateDevice CreateDevice = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
};

bool wanted(const VkPhysicalDeviceProperties& p, const char* select) {
  if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) return false;
  unsigned v = 0, d = 0;
  if (select && sscanf(select, "%x:%x", &v, &d) == 2) return p.vendorID == v && p.deviceID == d;
  return true;
}

void run(unsigned ms) {
  void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return;
  Vk vk;
  vk.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
  if (!vk.gipa) return;
  vk.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(vk.gipa(nullptr, "vkCreateInstance"));
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "gpu-host keepalive";
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  VkInstance inst;
  if (!vk.CreateInstance || vk.CreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return;
#define I(f) auto f = reinterpret_cast<PFN_vk##f>(vk.gipa(inst, "vk" #f))
  I(EnumeratePhysicalDevices);
  I(GetPhysicalDeviceProperties);
  I(GetPhysicalDeviceQueueFamilyProperties);
  I(GetPhysicalDeviceMemoryProperties);
  I(CreateDevice);
  I(GetDeviceProcAddr);
#undef I
  uint32_t n = 0;
  EnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pds(n);
  EnumeratePhysicalDevices(inst, &n, pds.data());
  const char* select = getenv("MESA_VK_DEVICE_SELECT");
  VkPhysicalDevice pd = VK_NULL_HANDLE;
  for (auto p : pds) {
    VkPhysicalDeviceProperties props;
    GetPhysicalDeviceProperties(p, &props);
    if (wanted(props, select)) {
      pd = p;
      fprintf(stderr, "gpu-host: GPU keepalive every %u ms on %s\n", ms, props.deviceName);
      break;
    }
  }
  if (!pd) return;
  uint32_t nq = 0;
  GetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
  std::vector<VkQueueFamilyProperties> qf(nq);
  GetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf.data());
  uint32_t family = UINT32_MAX;
  for (uint32_t i = 0; i < nq; ++i)
    if (qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
      family = i;
      break;
    }
  if (family == UINT32_MAX) return;
  float prio = 0.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = family;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  VkDevice dev;
  if (CreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) return;
#define D(f) auto f = reinterpret_cast<PFN_vk##f>(GetDeviceProcAddr(dev, "vk" #f))
  D(GetDeviceQueue);
  D(CreateBuffer);
  D(GetBufferMemoryRequirements);
  D(AllocateMemory);
  D(BindBufferMemory);
  D(CreateCommandPool);
  D(AllocateCommandBuffers);
  D(BeginCommandBuffer);
  D(CmdFillBuffer);
  D(EndCommandBuffer);
  D(CreateFence);
  D(QueueSubmit);
  D(WaitForFences);
  D(ResetFences);
#undef D
  VkQueue q;
  GetDeviceQueue(dev, family, 0, &q);
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = 4;
  bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buf;
  if (CreateBuffer(dev, &bci, nullptr, &buf) != VK_SUCCESS) return;
  VkMemoryRequirements req;
  GetBufferMemoryRequirements(dev, buf, &req);
  VkPhysicalDeviceMemoryProperties mp;
  GetPhysicalDeviceMemoryProperties(pd, &mp);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
    if (req.memoryTypeBits & (1u << i)) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = type;
  VkDeviceMemory mem;
  if (type == UINT32_MAX || AllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS || BindBufferMemory(dev, buf, mem, 0) != VK_SUCCESS)
    return;
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.queueFamilyIndex = family;
  VkCommandPool pool;
  if (CreateCommandPool(dev, &pci, nullptr, &pool) != VK_SUCCESS) return;
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  VkCommandBuffer cb;
  if (AllocateCommandBuffers(dev, &cai, &cb) != VK_SUCCESS) return;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  BeginCommandBuffer(cb, &bi);
  CmdFillBuffer(cb, buf, 0, 4, 0);
  EndCommandBuffer(cb);
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence;
  if (CreateFence(dev, &fci, nullptr, &fence) != VK_SUCCESS) return;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cb;
  const timespec period{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1000000L};
  for (;;) {
    nanosleep(&period, nullptr);
    // one in flight: while the GPU wakes this waits, and no ticks pile up behind it
    if (QueueSubmit(q, 1, &si, fence) != VK_SUCCESS) return;
    WaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
    ResetFences(dev, 1, &fence);
  }
}

__attribute__((constructor)) void start() {
  const char* e = getenv("GPU_KEEPALIVE_MS");
  const unsigned ms = e ? static_cast<unsigned>(atoi(e)) : 0;
  if (!ms) return;
  std::thread(run, ms).detach();
}

}  // namespace
