// vkshim —— 系统 Vulkan 加载器包装层。
// 启动器检测到设备存在驱动能力缺口时（VKSHIM_ENABLE=1）经本层加载，按缺口类型合成：
// 一、驱动缺失 VK_EXT_vertex_attribute_divisor 但提供 VK_KHR_vertex_attribute_divisor：
//   1. vkEnumerateDeviceExtensionProperties 补报 EXT 扩展；
//   2. vkCreateDevice 把启用列表里的 EXT 换成 KHR；EXT v1/v2 应用不传 features 结构，
//      而 KHR/核心把 divisor 用法门控在其后，链上缺位时补写启用节点
//      （两个特性位按驱动实际报告的支持情况置位）；
//   3. vkGetPhysicalDeviceProperties2 把 EXT properties 节点转接为 KHR 节点
//      （KHR 结构多一个 supportsNonZeroFirstInstance 字段，须用自有存储承接后回填）。
//   features（sType 1000190002）与 pipeline divisor state（sType 1000190001）的 sType
//   在注册表中 KHR 与 EXT 同值，经包装后可直达驱动，无需改写。
//   驱动原生带有 EXT 时全链路直通。
// 二、驱动核心能力位 fillModeNonSolid 缺失（线框/点填充多边形模式）：模拟为降级运行——
//   1. vkGetPhysicalDeviceFeatures(2) 谎报该能力位为开启，保证应用与游戏侧检测通过；
//   2. vkCreateDevice 时从启用 features（含 pNext 链 VkPhysicalDeviceFeatures2）剥除该位，
//      避免真驱动拒绝设备创建；调用后恢复应用内存；
//   3. vkCreateGraphicsPipelines 把非 VK_POLYGON_MODE_FILL 的管线降级为 FILL：
//      线框语义让位于可运行性（与 VulkanFix-Renderer 的 fill_mode_non_solid 模块同策略）。
//   能力探测针对每个物理设备独立进行，原生支持则全链路直通。

#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"

#if defined(__aarch64__) || defined(__x86_64__)
#define SYSTEM_VULKAN_LOADER_PATH "/system/lib64/libvulkan.so"
#else
#define SYSTEM_VULKAN_LOADER_PATH "/system/lib/libvulkan.so"
#endif

#define EXT_SPEC_VERSION 3
#define MAX_TRACKED_PHYSICAL_DEVICES 8
#define MAX_TRACKED_DEVICES 16

// NDK 的 vulkan_core.h 只带核心定义：VK_KHR_push_descriptor 的两个标志位在部分 NDK
// 版本里没有声明，缺失时按规范固定值补（注册表定义，永不变更）
#ifndef VK_PIPELINE_CREATE_PUSH_DESCRIPTOR_BIT_KHR
#define VK_PIPELINE_CREATE_PUSH_DESCRIPTOR_BIT_KHR ((VkPipelineCreateFlags) 0x00000004U)
#endif
#ifndef VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR
#define VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR ((VkDescriptorSetLayoutCreateFlags) 0x00000001U)
#endif
#ifndef VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME
#define VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME "VK_KHR_push_descriptor"
#endif
#ifndef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT ((VkStructureType) 1000190002)
#endif
#ifndef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT ((VkStructureType) 1000190003)
#endif

// 驱动能力判定：
// translate 表示 EXT divisor 需经 KHR 合成；add_khr 表示设备创建时需补上 KHR 扩展名；
// fns_emulated 表示核心能力位 fillModeNonSolid 原生缺失，需模拟（谎报 + 管线降级）；
// divisor_feature / zero_divisor_feature 为驱动对两个 divisor 特性位的报告值，
// 启用驱动不支持的位会让设备创建失败（VK_ERROR_FEATURE_NOT_PRESENT）
// divisor_liar 表示驱动既无 EXT 也无 KHR divisor 扩展名（Mali blob 常见形态）：
//   谎报 EXT 名与 vertexAttributeInstanceRateDivisor 特性位——硬件层 per-instance
//   步进 divisor=1 是 VK_VERTEX_INPUT_RATE_INSTANCE 的核心语义，驱动会忽略未知的
//   divisor 管线结构并按默认 divisor=1 执行，与 MC 实际用法一致；zero divisor 位不谎报。
// push_desc_emulated 表示驱动缺 VK_KHR_push_descriptor：谎报扩展名、剥除启用名单与
//   管线/集合布局的 push 标志，vkCmdPushDescriptorSetKHR 以影子集合模拟
//   （更新影子集后立即绑定，语义等价于常规描述符更新+绑定）。
struct driver_mode {
    bool translate;
    bool add_khr;
    bool fns_emulated;
    bool divisor_feature;
    bool zero_divisor_feature;
    bool divisor_liar;
    bool push_desc_emulated;
};

// 已创建的逻辑设备是否处于 fillModeNonSolid 模拟（管线降级只对这些设备生效）
static VkDevice g_tracked_devices[MAX_TRACKED_DEVICES];
static bool g_device_fns_emulated[MAX_TRACKED_DEVICES];
static int g_tracked_device_count;

// 与 VkBaseOutStructure ABI 相同，pNext 用 void* 便于链改写
struct chain_node {
    VkStructureType sType;
    void* pNext;
};

static void* g_loader;
static bool g_ready;

static PFN_vkCreateInstance real_create_instance;
static PFN_vkDestroyInstance real_destroy_instance;
static PFN_vkEnumerateInstanceExtensionProperties real_enumerate_instance_extension_properties;
static PFN_vkEnumerateInstanceLayerProperties real_enumerate_instance_layer_properties;
static PFN_vkEnumerateInstanceVersion real_enumerate_instance_version;
static PFN_vkGetInstanceProcAddr real_get_instance_proc_addr;
static PFN_vkGetDeviceProcAddr real_get_device_proc_addr;

// 加载器返回的实例级桩按传入句柄分派，跨实例通用，解析一次即可
// Vulkan 1.3 的 vkQueueSubmit2 与 KHR 别名同签名：pSubmits 指向的结构类型不同，
// ABI 上均为指针，故用 const void* 承接，避免依赖具体 NDK 头版本
typedef VkResult (VKAPI_PTR *PFN_vkshim_queue_submit2)(VkQueue queue, uint32_t submitCount,
                                                       const void* pSubmits, VkFence fence);

static struct {
    PFN_vkEnumeratePhysicalDevices enumerate_physical_devices;
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extension_properties;
    PFN_vkGetPhysicalDeviceFeatures get_physical_device_features;
    PFN_vkGetPhysicalDeviceFeatures2 get_physical_device_features2;
    PFN_vkGetPhysicalDeviceProperties get_physical_device_properties;
    PFN_vkGetPhysicalDeviceProperties2 get_physical_device_properties2;
    PFN_vkGetPhysicalDeviceProperties2KHR get_physical_device_properties2_khr;
    PFN_vkCreateDevice create_device;
    // device 级命令，经实例级 gipa 解析到的 trampoline，按传入 device 分派
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines;
    PFN_vkCreateComputePipelines create_compute_pipelines;
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout;
    PFN_vkCreatePipelineLayout create_pipeline_layout;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
    PFN_vkCreateDescriptorPool create_descriptor_pool;
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets;
    PFN_vkUpdateDescriptorSets update_descriptor_sets;
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets;
    PFN_vkCmdPushDescriptorSetKHR cmd_push_descriptor_set;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkDeviceWaitIdle device_wait_idle;
    PFN_vkshim_queue_submit2 queue_submit2;
    PFN_vkshim_queue_submit2 queue_submit2_khr;
    PFN_vkFreeDescriptorSets free_descriptor_sets;
    // 影子集合回收改为 GPU 完成信号驱动：提交次数与实际完成之间没有对应关系，
    // 按计数回收会在 GPU 落后时释放仍在被读取的集合（use-after-free）
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkGetFenceStatus get_fence_status;
    PFN_vkResetFences reset_fences;
    PFN_vkGetDeviceQueue get_device_queue;
} real;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPhysicalDevice g_physical_devices[MAX_TRACKED_PHYSICAL_DEVICES];
static struct driver_mode g_physical_device_modes[MAX_TRACKED_PHYSICAL_DEVICES];
static int g_physical_device_count;

static VkResult shim_enumerate_physical_devices(VkInstance instance, uint32_t* pPhysicalDeviceCount,
                                                VkPhysicalDevice* pPhysicalDevices);
static VkResult shim_enumerate_device_extension_properties(VkPhysicalDevice physicalDevice, const char* pLayerName,
                                                           uint32_t* pPropertyCount,
                                                           VkExtensionProperties* pProperties);
static void shim_get_physical_device_properties2(VkPhysicalDevice physicalDevice,
                                                 VkPhysicalDeviceProperties2* pProperties);
static void shim_get_physical_device_properties2_khr(VkPhysicalDevice physicalDevice,
                                                     VkPhysicalDeviceProperties2* pProperties);
static void shim_get_physical_device_features(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures* pFeatures);
static void shim_get_physical_device_features2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2* pFeatures);
static void shim_get_physical_device_features2_khr(VkPhysicalDevice physicalDevice,
                                                   VkPhysicalDeviceFeatures2* pFeatures);
static VkResult shim_create_device(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                                   const VkAllocationCallbacks* pAllocator, VkDevice* pDevice);
static VkResult shim_create_graphics_pipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
                                                const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                                const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines);
static VkResult shim_create_compute_pipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
                                              const VkComputePipelineCreateInfo* pCreateInfos,
                                              const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines);
static VkResult shim_create_descriptor_set_layout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                                  const VkAllocationCallbacks* pAllocator,
                                                  VkDescriptorSetLayout* pSetLayout);
static VkResult shim_create_pipeline_layout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo,
                                            const VkAllocationCallbacks* pAllocator, VkPipelineLayout* pPipelineLayout);
static void shim_destroy_pipeline_layout(VkDevice device, VkPipelineLayout pipelineLayout,
                                         const VkAllocationCallbacks* pAllocator);
static void shim_cmd_push_descriptor_set(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
                                         VkPipelineLayout layout, uint32_t set, uint32_t descriptorWriteCount,
                                         const VkWriteDescriptorSet* pDescriptorWrites);
static void shim_get_device_queue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                                  VkQueue* pQueue);
VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit(VkQueue queue, uint32_t submitCount,
                                                 const VkSubmitInfo* pSubmits, VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit2(VkQueue queue, uint32_t submitCount,
                                                  const void* pSubmits, VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit2_khr(VkQueue queue, uint32_t submitCount,
                                                      const void* pSubmits, VkFence fence);

static bool extension_list_contains(const VkExtensionProperties* list, uint32_t count, const char* name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(list[i].extensionName, name) == 0) return true;
    }
    return false;
}

// 链上是否存在指定 sType 的节点，存在时返回首个匹配节点
static struct chain_node* chain_find(const void* pNext, VkStructureType sType) {
    struct chain_node* node = (struct chain_node*) pNext;
    while (node != NULL) {
        if (node->sType == sType) return node;
        node = (struct chain_node*) node->pNext;
    }
    return NULL;
}

// 把 node 接到 *head_link 链尾，返回原链尾的链接槽（原值必为 NULL），调用后须将其置回 NULL 摘除
static void** chain_splice_tail(void** head_link, void* node) {
    struct chain_node* last = *head_link;
    if (last == NULL) {
        *head_link = node;
        return head_link;
    }
    while (last->pNext != NULL) last = (struct chain_node*) last->pNext;
    last->pNext = node;
    return &last->pNext;
}

static struct driver_mode compute_driver_mode(VkPhysicalDevice physicalDevice) {
    struct driver_mode mode = {false, false, false, false, false};
    if (real.enumerate_device_extension_properties == NULL) return mode;

    uint32_t count = 0;
    if (real.enumerate_device_extension_properties(physicalDevice, NULL, &count, NULL) != VK_SUCCESS) {
        return mode;
    }
    VkExtensionProperties* list = NULL;
    if (count > 0) {
        list = malloc(count * sizeof(VkExtensionProperties));
        if (list == NULL ||
            real.enumerate_device_extension_properties(physicalDevice, NULL, &count, list) != VK_SUCCESS) {
            free(list);
            return mode;
        }
    }
    bool hasExt = extension_list_contains(list, count, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    bool hasKHR = extension_list_contains(list, count, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    bool hasPush = extension_list_contains(list, count, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    free(list);

    mode.push_desc_emulated = !hasPush;
    // 运行时开关：VKSHIM_PUSH_EMU=0 完全关闭 push descriptor 模拟。
    // 关闭后不谎报 VK_KHR_push_descriptor，应用会走自己的 fallback 路径
    // （MC 的 renderpearl 后端自带普通描述符集路径）。
    // 用于 A/B 对照，以及模拟逻辑出问题时的紧急兜底。
    // 默认开启（保持既有行为），仅在显式设为 "0" 时关闭。
    if (mode.push_desc_emulated) {
        const char* pushEmuEnv = getenv("VKSHIM_PUSH_EMU");
        if (pushEmuEnv != NULL && pushEmuEnv[0] == '0' && pushEmuEnv[1] == '\0') {
            mode.push_desc_emulated = false;
            FCL_LOG("vkshim: push descriptor emulation disabled by VKSHIM_PUSH_EMU=0");
        }
    }
    if (hasExt) return mode;
    // 仅在驱动声明 KHR 扩展时合成；两者皆无时走下方谎报分支
    if (hasKHR) {
        mode.translate = true;
        mode.add_khr = true;
        // 补写启用节点前先取驱动报告的特性位；KHR divisor 的最低要求为 Vulkan 1.1，
        // 核心查询接口在该版本必然可用，不可用时仅启用 divisor 功能本身、零 divisor 位关闭
        if (real.get_physical_device_features2 != NULL) {
            VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR divisorFeatures = {
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR,
                    NULL,
                    VK_FALSE,
                    VK_FALSE,
            };
            VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features2.pNext = &divisorFeatures;
            real.get_physical_device_features2(physicalDevice, &features2);
            mode.divisor_feature = divisorFeatures.vertexAttributeInstanceRateDivisor == VK_TRUE;
            mode.zero_divisor_feature = divisorFeatures.vertexAttributeInstanceRateZeroDivisor == VK_TRUE;
        } else {
            mode.divisor_feature = true;
        }
        return mode;
    }
    // 驱动既不报 EXT 也不报 KHR（Mali blob 常见形态）：谎报 EXT 名并置位 divisor 特性，
    // zero divisor 位保持 false（MC 必需项仅为 vertexAttributeInstanceRateDivisor）
    mode.divisor_liar = true;
    mode.divisor_feature = true;
    mode.zero_divisor_feature = false;
    return mode;
}

// fillModeNonSolid 原生支持探测：核心能力位与扩展不同，没有可转接的等价接口，
// 缺失时走降级模拟（谎报 + 管线 fill mode 回退为 FILL），原生支持则直通
static bool compute_fns_emulated(VkPhysicalDevice physicalDevice) {
    if (real.get_physical_device_features == NULL) return false;
    VkPhysicalDeviceFeatures feat;
    real.get_physical_device_features(physicalDevice, &feat);
    return feat.fillModeNonSolid == VK_FALSE;
}

// 查询并登记物理设备的驱动模式；重复查询幂等
static struct driver_mode driver_mode_of(VkPhysicalDevice physicalDevice) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_physical_device_count; i++) {
        if (g_physical_devices[i] == physicalDevice) {
            struct driver_mode cached = g_physical_device_modes[i];
            pthread_mutex_unlock(&g_lock);
            return cached;
        }
    }
    pthread_mutex_unlock(&g_lock);
    // compute 经真实加载器查询，放在锁外，避免与真驱动内部的锁重入；
    // 并发首查由登记前的重查兜底（重复登记无害但避免）
    struct driver_mode mode = compute_driver_mode(physicalDevice);
    mode.fns_emulated = compute_fns_emulated(physicalDevice);
    FCL_LOG("vkshim: pd %p mode translate=%d add_khr=%d fns_emulated=%d divisor_feat=%d zero_divisor_feat=%d liar=%d push_emu=%d",
            physicalDevice, mode.translate, mode.add_khr, mode.fns_emulated, mode.divisor_feature,
            mode.zero_divisor_feature, mode.divisor_liar, mode.push_desc_emulated);
    pthread_mutex_lock(&g_lock);
    bool registered = false;
    for (int i = 0; i < g_physical_device_count; i++) {
        if (g_physical_devices[i] == physicalDevice) registered = true;
    }
    if (!registered && g_physical_device_count < MAX_TRACKED_PHYSICAL_DEVICES) {
        g_physical_devices[g_physical_device_count] = physicalDevice;
        g_physical_device_modes[g_physical_device_count] = mode;
        g_physical_device_count++;
    }
    pthread_mutex_unlock(&g_lock);
    return mode;
}

// 解析实例级真实函数指针。加载器返回的桩按传入句柄分派，对任意 VkInstance /
// VkPhysicalDevice 均有效，故除 vkCreateInstance 外还可由任一包装入口惰性触发
// （应用可能经 gipa(NULL, "vkCreateInstance") 拿到真加载器的创建函数，绕过本 shim）
static void ensure_instance_procs(const void* dispatchable) {
    if (dispatchable == NULL || real.create_device != NULL) return;
    pthread_mutex_lock(&g_lock);
    if (real.create_device == NULL) {
        real.enumerate_physical_devices = (PFN_vkEnumeratePhysicalDevices) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkEnumeratePhysicalDevices");
        real.enumerate_device_extension_properties = (PFN_vkEnumerateDeviceExtensionProperties)
                real_get_instance_proc_addr((VkInstance) dispatchable, "vkEnumerateDeviceExtensionProperties");
        real.get_physical_device_features = (PFN_vkGetPhysicalDeviceFeatures) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkGetPhysicalDeviceFeatures");
        real.get_physical_device_features2 = (PFN_vkGetPhysicalDeviceFeatures2) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkGetPhysicalDeviceFeatures2");
        real.get_physical_device_properties = (PFN_vkGetPhysicalDeviceProperties) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkGetPhysicalDeviceProperties");
        real.get_physical_device_properties2 = (PFN_vkGetPhysicalDeviceProperties2) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkGetPhysicalDeviceProperties2");
        real.get_physical_device_properties2_khr = (PFN_vkGetPhysicalDeviceProperties2KHR)
                real_get_instance_proc_addr((VkInstance) dispatchable, "vkGetPhysicalDeviceProperties2KHR");
        real.create_device = (PFN_vkCreateDevice) real_get_instance_proc_addr((VkInstance) dispatchable,
                                                                              "vkCreateDevice");
        // device 级 trampoline，按后续传入的 device 分派，全局解析一次即可
        real.create_graphics_pipelines = (PFN_vkCreateGraphicsPipelines) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCreateGraphicsPipelines");
        real.create_compute_pipelines = (PFN_vkCreateComputePipelines) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCreateComputePipelines");
        real.create_descriptor_set_layout = (PFN_vkCreateDescriptorSetLayout) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCreateDescriptorSetLayout");
        real.create_pipeline_layout = (PFN_vkCreatePipelineLayout) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCreatePipelineLayout");
        real.destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkDestroyPipelineLayout");
        real.create_descriptor_pool = (PFN_vkCreateDescriptorPool) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCreateDescriptorPool");
        real.allocate_descriptor_sets = (PFN_vkAllocateDescriptorSets) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkAllocateDescriptorSets");
        real.update_descriptor_sets = (PFN_vkUpdateDescriptorSets) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkUpdateDescriptorSets");
        real.cmd_bind_descriptor_sets = (PFN_vkCmdBindDescriptorSets) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCmdBindDescriptorSets");
        // 驱动不支持 push_descriptor 时加载器可能返回 NULL，仅原生设备直通时需要
        real.cmd_push_descriptor_set = (PFN_vkCmdPushDescriptorSetKHR) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCmdPushDescriptorSetKHR");
        // 影子集合逐次分配后需要按代际回收：提交推进代际，free 归还池
        real.queue_submit = (PFN_vkQueueSubmit) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkQueueSubmit");
        // 池耗尽的最后兜底：等待 GPU 空闲后回收旧代际，保证分配一定能向前推进
        real.device_wait_idle = (PFN_vkDeviceWaitIdle) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkDeviceWaitIdle");
        // 1.3 新后端可能走 vkQueueSubmit2：不接管则代际不推进，影子集合永不回收
        real.queue_submit2 = (PFN_vkshim_queue_submit2) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkQueueSubmit2");
        real.queue_submit2_khr = (PFN_vkshim_queue_submit2) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkQueueSubmit2KHR");
        real.free_descriptor_sets = (PFN_vkFreeDescriptorSets) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkFreeDescriptorSets");
        // 影子集合按 fence 完成信号回收，需要这四个入口
        real.create_fence = (PFN_vkCreateFence) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkCreateFence");
        real.destroy_fence = (PFN_vkDestroyFence) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkDestroyFence");
        real.get_fence_status = (PFN_vkGetFenceStatus) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkGetFenceStatus");
        real.reset_fences = (PFN_vkResetFences) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkResetFences");
        // queue → device 映射：vkQueueSubmit 只有 queue 句柄，建 fence 需要 device
        real.get_device_queue = (PFN_vkGetDeviceQueue) real_get_instance_proc_addr(
                (VkInstance) dispatchable, "vkGetDeviceQueue");
    }
    pthread_mutex_unlock(&g_lock);
}

static void __attribute__((constructor)) vkshim_init(void) {
    // 测试与诊断用：允许指定被包装的加载器路径
    const char* overridePath = getenv("VKSHIM_LOADER_PATH");
    const char* path = (overridePath != NULL && overridePath[0] != '\0') ? overridePath
                                                                         : SYSTEM_VULKAN_LOADER_PATH;
    g_loader = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
    if (g_loader == NULL && overridePath == NULL) {
        g_loader = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (g_loader == NULL) {
        FCL_LOG("vkshim: failed to load vulkan loader: %s", dlerror());
        return;
    }

    real_create_instance = (PFN_vkCreateInstance) dlsym(g_loader, "vkCreateInstance");
    real_destroy_instance = (PFN_vkDestroyInstance) dlsym(g_loader, "vkDestroyInstance");
    real_enumerate_instance_extension_properties =
            (PFN_vkEnumerateInstanceExtensionProperties) dlsym(g_loader, "vkEnumerateInstanceExtensionProperties");
    real_enumerate_instance_layer_properties =
            (PFN_vkEnumerateInstanceLayerProperties) dlsym(g_loader, "vkEnumerateInstanceLayerProperties");
    real_enumerate_instance_version = (PFN_vkEnumerateInstanceVersion) dlsym(g_loader, "vkEnumerateInstanceVersion");
    real_get_instance_proc_addr = (PFN_vkGetInstanceProcAddr) dlsym(g_loader, "vkGetInstanceProcAddr");
    real_get_device_proc_addr = (PFN_vkGetDeviceProcAddr) dlsym(g_loader, "vkGetDeviceProcAddr");

    g_ready = real_create_instance != NULL && real_get_instance_proc_addr != NULL &&
              real_enumerate_instance_extension_properties != NULL;
    FCL_LOG("vkshim: wrapping %s, ready=%d", path, g_ready);
}

static VkResult shim_enumerate_device_extension_properties(VkPhysicalDevice physicalDevice, const char* pLayerName,
                                                           uint32_t* pPropertyCount,
                                                           VkExtensionProperties* pProperties) {
    ensure_instance_procs(physicalDevice);
    if (pLayerName != NULL) {
        return real.enumerate_device_extension_properties(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    if (real.enumerate_device_extension_properties == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    struct driver_mode mode = driver_mode_of(physicalDevice);
    // 需要补报的扩展名（谎报 EXT divisor / 缺失的 push_descriptor），native 已有则跳过
    const char* extra[2];
    uint32_t extraCount = 0;
    if (mode.divisor_liar) extra[extraCount++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    if (mode.push_desc_emulated) extra[extraCount++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (extraCount == 0) {
        return real.enumerate_device_extension_properties(physicalDevice, NULL, pPropertyCount, pProperties);
    }

    uint32_t realCount = 0;
    VkResult result = real.enumerate_device_extension_properties(physicalDevice, NULL, &realCount, NULL);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return result;

    VkExtensionProperties* realList = NULL;
    if (realCount > 0) {
        realList = malloc(realCount * sizeof(VkExtensionProperties));
        if (realList == NULL) return VK_ERROR_OUT_OF_HOST_MEMORY;
        result = real.enumerate_device_extension_properties(physicalDevice, NULL, &realCount, realList);
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
            free(realList);
            return result;
        }
    }

    const char* toAdd[2];
    uint32_t addable = 0;
    for (uint32_t i = 0; i < extraCount; i++) {
        if (!extension_list_contains(realList, realCount, extra[i])) toAdd[addable++] = extra[i];
    }
    uint32_t total = realCount + addable;

    if (pProperties == NULL) {
        *pPropertyCount = total;
        free(realList);
        return VK_SUCCESS;
    }

    uint32_t limit = *pPropertyCount < total ? *pPropertyCount : total;
    uint32_t fromReal = limit < realCount ? limit : realCount;
    if (fromReal > 0) memcpy(pProperties, realList, fromReal * sizeof(VkExtensionProperties));
    for (uint32_t i = 0; i < addable && fromReal + i < limit; i++) {
        VkExtensionProperties* entry = &pProperties[fromReal + i];
        strcpy(entry->extensionName, toAdd[i]);
        entry->specVersion = strcmp(toAdd[i], VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) == 0
                ? EXT_SPEC_VERSION : 1;
    }
    *pPropertyCount = limit;
    free(realList);
    return limit < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static void translate_properties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2* pProperties,
                                  PFN_vkGetPhysicalDeviceProperties2 realFn) {
    ensure_instance_procs(physicalDevice);
    struct driver_mode mode = driver_mode_of(physicalDevice);
    if (mode.divisor_liar && pProperties != NULL) {
        // 驱动不认识 EXT divisor properties 结构（原样留零），按谎报语义回填合理上限；
        // MC 仅需 maxVertexAttribDivisor 覆盖其实际使用的 divisor 值（1）
        realFn(physicalDevice, pProperties);
        void** liarLink = &pProperties->pNext;
        while (*liarLink != NULL) {
            struct chain_node* liarNode = *liarLink;
            if (liarNode->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT) {
                VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT* liarExt =
                        (VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT*) liarNode;
                liarExt->maxVertexAttribDivisor = 0xFFFFFFFFu;
                break;
            }
            liarLink = &liarNode->pNext;
        }
        return;
    }
    if (!mode.translate || pProperties == NULL) {
        realFn(physicalDevice, pProperties);
        return;
    }

    // EXT properties 结构比 KHR 少一个 supportsNonZeroFirstInstance 字段，
    // 不能原地改 sType 让驱动直写，须用自有 KHR 存储承接后回填
    void** link = &pProperties->pNext;
    VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT* ext = NULL;
    while (*link != NULL) {
        struct chain_node* node = *link;
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT) {
            ext = (VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT*) node;
            break;
        }
        link = &node->pNext;
    }
    if (ext == NULL) {
        realFn(physicalDevice, pProperties);
        return;
    }

    VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR khr;
    khr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR;
    khr.pNext = ext->pNext;
    khr.maxVertexAttribDivisor = 0;
    khr.supportsNonZeroFirstInstance = VK_FALSE;

    *link = &khr;
    realFn(physicalDevice, pProperties);
    ext->maxVertexAttribDivisor = khr.maxVertexAttribDivisor;
    *link = ext;
}

// 登记 fillModeNonSolid 模拟的逻辑设备；表满时不再跟踪（该设备管线不降级，极端边界）
static void register_device_fns_emulation(VkDevice device, bool fnsEmulated) {
    if (!fnsEmulated) return;
    pthread_mutex_lock(&g_lock);
    bool registered = false;
    for (int i = 0; i < g_tracked_device_count; i++) {
        if (g_tracked_devices[i] == device) registered = true;
    }
    if (!registered && g_tracked_device_count < MAX_TRACKED_DEVICES) {
        g_tracked_devices[g_tracked_device_count] = device;
        g_device_fns_emulated[g_tracked_device_count] = true;
        g_tracked_device_count++;
    }
    pthread_mutex_unlock(&g_lock);
}

static bool device_fns_emulated(VkDevice device) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_tracked_device_count; i++) {
        if (g_tracked_devices[i] == device) {
            pthread_mutex_unlock(&g_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return false;
}

// ---------- VK_KHR_push_descriptor 模拟状态 ----------
// 容量：MC 26.2+ 的 renderpearl 管线会创建数百至数千个 pipeline layout，
// 原 64/256 的固定上限会提前打满，导致后续布局不被跟踪、
// push 更新被静默丢弃（表现为 3376 次 dropped 与画面损坏）。
// 这里按“远超实际用量”的数量给定，仍为静态数组，避免引入动态分配与失败路径。
#define MAX_PUSH_DEVICES 8
#define MAX_PUSH_LAYOUTS 4096
#define MAX_PUSH_SHADOWS 65536
#define MAX_PUSH_SETS_PER_LAYOUT 16
// 影子集合按创建代际回收：保留最近 N 代，更早的在 vkQueueSubmit 时释放。
// 集合被提交中的命令缓冲引用期间不可释放；双/三重缓冲只需 2~3 帧，
// 取 4 代为安全余量。实测 16 代在 16 区块视距下约需 64000 个集合，
// 正好顶到池上限，故必须收紧
#define PUSH_SHADOW_EPOCH_KEEP 4
// fence 代际环大小。每次拦截提交分配一个 fence，GPU signal 后才允许释放该代集合。
// 环要能容纳「已经提交但还没完成」的全部代际；GPU 严重落后时（实测有 40 ticks 延迟）
// 这个数量会远超 PUSH_SHADOW_EPOCH_KEEP，故独立设定，不与保留窗口耦合。
// 32 代在 60fps 下约覆盖 0.5 秒积压，足够吸收卡顿；超出时退回设备空闲兜底。
#define PUSH_FENCE_RING 32
// 完全拿不到 fence 信号时的兜底计数窗口。
// 旧值 4 太小（GPU 落后时不足以保护），这里放大到 64，
// 按 60fps 约覆盖 1 秒。仅作为最后手段，正常路径走 fence。
#define PUSH_SHADOW_EPOCH_KEEP_FALLBACK 64

// 推送描述符的影子集合：应用 push 后立即以常规描述符更新+绑定等价替换，
// 管线侧的 push 标志已在创建时剥除，驱动按普通描述符集读取
struct push_layout_entry {
    VkPipelineLayout layout;
    VkDevice device;
    uint32_t setCount;
    VkDescriptorSetLayout setLayouts[MAX_PUSH_SETS_PER_LAYOUT];
};
// 每次 push 必须独占一个集合：驱动在命令缓冲执行时才读取描述符内容，
// 若按 (layout, set) 复用同一集合，同一帧内后一次 push 会覆盖前一次，
// 该帧所有 draw 便读到同一份描述符（地形全黑、UI 元素错位的直接原因）
struct push_shadow_entry {
    VkDescriptorSet shadow;
    VkDevice device;
    uint64_t epoch;
};

static pthread_mutex_t g_push_lock = PTHREAD_MUTEX_INITIALIZER;
static VkDevice g_push_devices[MAX_PUSH_DEVICES];
static int g_push_device_count;
static VkDescriptorPool g_push_pools[MAX_PUSH_DEVICES];
static struct push_layout_entry g_push_layouts[MAX_PUSH_LAYOUTS];
static int g_push_layout_count;
static struct push_shadow_entry g_push_shadows[MAX_PUSH_SHADOWS];
static int g_push_shadow_count;
static uint64_t g_push_epoch = 1;
// fence 环：每项记录「该代际是否已被 GPU 执行完成」。
// 用 uint64 的 epoch 标记而非直接存 fence，避免每帧创建/销毁 fence 的开销
struct push_fence_slot {
    VkFence fence;          // 复用池中的 fence；VK_NULL_HANDLE 表示未创建
    VkDevice device;
    uint64_t epoch;         // 本 slot 当前跟踪的代际；0 表示空闲
    bool pending;           // true = 已提交、未确认完成
    bool owned;             // true = 本 shim 创建的 fence（完成态需 reset 复用）；
                            // false = 应用传入的 fence（只轮询，绝不改动）
};
static struct push_fence_slot g_push_fences[PUSH_FENCE_RING];
static int g_push_fence_next;
static bool g_push_fence_disabled;    // fence 不可用（指针缺失或创建失败）时退回旧的计数回收
static bool g_push_fence_logged;
static uint64_t g_push_gpu_done_epoch;   // 已确认完成的最高代际

// queue → device 关联表。
// vkQueueSubmit 只拿到 VkQueue，但创建 fence 需要 VkDevice。
// VkQueue 是不可解引用的句柄，无法从它推出 device，
// 因此在 shim_create_device 之后的 vkGetDeviceQueue 调用处登记映射。
// 同一 device 通常只有 1~2 个队列（图形 + 传输），8 个槽足够。
#define MAX_PUSH_QUEUES 8
struct push_queue_entry {
    VkQueue queue;
    VkDevice device;
};
static struct push_queue_entry g_push_queues[MAX_PUSH_QUEUES];
static int g_push_queue_count;

static void push_register_queue_locked(VkQueue queue, VkDevice device) {
    if (queue == VK_NULL_HANDLE || device == VK_NULL_HANDLE) return;
    for (int i = 0; i < g_push_queue_count; i++) {
        if (g_push_queues[i].queue == queue) {
            g_push_queues[i].device = device;
            return;
        }
    }
    if (g_push_queue_count < MAX_PUSH_QUEUES) {
        g_push_queues[g_push_queue_count].queue = queue;
        g_push_queues[g_push_queue_count].device = device;
        g_push_queue_count++;
    }
}

// 查 queue 对应的 device；未登记返回 VK_NULL_HANDLE（调用方走兜底路径）
static VkDevice push_device_for_queue(VkQueue queue) {
    if (queue == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_push_lock);
    VkDevice device = VK_NULL_HANDLE;
    for (int i = 0; i < g_push_queue_count; i++) {
        if (g_push_queues[i].queue == queue) {
            device = g_push_queues[i].device;
            break;
        }
    }
    pthread_mutex_unlock(&g_push_lock);
    return device;
}
static bool g_push_overflow_logged;
static bool g_push_alloc_fail_logged;
static bool g_push_submit_seen_logged;
static bool g_push_submit_hook_logged;
// 详细打桩：VKSHIM_TRACE_PUSH=1 时打印每次 push 与回收的完整细节。
// 用于定位具体是哪一次推送到崩溃、回收节奏是否异常。
// 默认关闭，避免高频日志本身拖慢渲染（实测 19200 次提交 × 每次多行会显著影响性能）。
static bool g_push_trace;
static bool g_push_trace_init;

// 惰性读取 VKSHIM_TRACE_PUSH。放在首次使用时读，避免构造函数阶段
// 与 getenv 的线程安全边界纠缠
static bool push_trace_enabled(void) {
    if (!g_push_trace_init) {
        const char* v = getenv("VKSHIM_TRACE_PUSH");
        g_push_trace = (v != NULL && v[0] == '1');
        if (g_push_trace) {
            FCL_LOG("vkshim: detailed push tracing enabled (VKSHIM_TRACE_PUSH=1)");
        }
        g_push_trace_init = true;
    }
    return g_push_trace;
}

static void register_device_push_emulation(VkDevice device) {
    pthread_mutex_lock(&g_push_lock);
    bool registered = false;
    for (int i = 0; i < g_push_device_count; i++) {
        if (g_push_devices[i] == device) registered = true;
    }
    if (!registered && g_push_device_count < MAX_PUSH_DEVICES) {
        g_push_devices[g_push_device_count++] = device;
    }
    pthread_mutex_unlock(&g_push_lock);
}

static bool device_push_emulated(VkDevice device) {
    pthread_mutex_lock(&g_push_lock);
    for (int i = 0; i < g_push_device_count; i++) {
        if (g_push_devices[i] == device) {
            pthread_mutex_unlock(&g_push_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_push_lock);
    return false;
}

// 取设备的影子描述符池（惰性创建）。调用方持有 g_push_lock
static VkDescriptorPool push_pool_for_device_locked(VkDevice device) {
    int idx = -1;
    for (int i = 0; i < g_push_device_count; i++) {
        if (g_push_devices[i] == device) { idx = i; break; }
    }
    if (idx < 0) return VK_NULL_HANDLE;
    if (g_push_pools[idx] != VK_NULL_HANDLE) return g_push_pools[idx];
    if (real.create_descriptor_pool == NULL) return VK_NULL_HANDLE;

    VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_SAMPLER, 16384},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 32768},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16384},
            {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 16384},
            {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 16384},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 65536},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 65536},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16384},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 16384},
            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 8192},
    };
    VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    // 影子集合逐次 push 独立分配、按代际归还：FREE_DESCRIPTOR_SET_BIT 必须开启，
    // 否则回收后空间不会回到池中，长时间运行必然耗尽
    ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    ci.maxSets = 131072;
    ci.poolSizeCount = (uint32_t) (sizeof(sizes) / sizeof(sizes[0]));
    ci.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (real.create_descriptor_pool(device, &ci, NULL, &pool) != VK_SUCCESS) {
        FCL_LOG("vkshim: push emulation pool create failed");
        return VK_NULL_HANDLE;
    }
    g_push_pools[idx] = pool;
    return pool;
}

// 释放 epoch <= keep_epoch 的影子集合，把空间还回池（调用方持 g_push_lock）
static void push_shadow_reclaim_locked(uint64_t keep_epoch) {
    if (real.free_descriptor_sets == NULL) return;
    int i = 0;
    while (i < g_push_shadow_count) {
        if (g_push_shadows[i].epoch <= keep_epoch) {
            VkDescriptorPool pool = push_pool_for_device_locked(g_push_shadows[i].device);
            if (pool != VK_NULL_HANDLE) {
                real.free_descriptor_sets(g_push_shadows[i].device, pool, 1, &g_push_shadows[i].shadow);
            }
            g_push_shadow_count--;
            if (i != g_push_shadow_count) g_push_shadows[i] = g_push_shadows[g_push_shadow_count];
        } else {
            i++;
        }
    }
}

// ---------- fence 驱动的安全回收 ----------
// 轮询所有 pending 的 fence，把已完成的代际记为「GPU 已完成」。
// 返回已确认完成的最大代际。调用方持 g_push_lock。
//
// 设计要点：这里只做轮询不做等待。vkGetFenceStatus 立即返回，
// 已完成则收集进度，未完成就跳过——不能阻塞渲染线程。
static uint64_t push_poll_fences_locked(void) {
    if (real.get_fence_status == NULL) return g_push_gpu_done_epoch;
    // 安全边界按「最小未完成代际」计算，而不是「最大已完成代际」。
    // 原因：多个 queue 并发提交时 fence 可能乱序 signal，
    // 若取最大已完成值，会出现「epoch 10 已完成、epoch 5 仍在跑」
    // 却把 epoch 5 的集合一并释放的情况——又是 use-after-free。
    // 正确做法：只要有一个代际没完成，它之后（含它自己）一律不释放。
    uint64_t lowest_pending = 0;   // 0 表示没有 pending
    int pending_count = 0;
    for (int i = 0; i < PUSH_FENCE_RING; i++) {
        struct push_fence_slot* slot = &g_push_fences[i];
        if (!slot->pending || slot->fence == VK_NULL_HANDLE) continue;
        VkResult st = real.get_fence_status(slot->device, slot->fence);
        if (st == VK_SUCCESS) {
            // 完成：slot 转为空闲
            slot->pending = false;
            slot->epoch = 0;
            // 只复位自建 fence：应用 fence 归应用所有，本 shim 不得 reset，
            // 否则会破坏应用自己的 fence 状态机
            if (slot->owned && real.reset_fences != NULL) {
                real.reset_fences(slot->device, 1, &slot->fence);
            }
            if (!slot->owned) {
                // 应用 fence 下次可能被应用自己销毁/复用，清空引用
                slot->fence = VK_NULL_HANDLE;
            }
        } else if (st != VK_NOT_READY) {
            // VK_ERROR_DEVICE_LOST 等情况：按已完成处理，
            // 否则该 slot 永久占住，环会耗尽
            slot->pending = false;
            slot->epoch = 0;
        } else {
            // 仍未完成：更新最小边界
            pending_count++;
            if (lowest_pending == 0 || slot->epoch < lowest_pending) {
                lowest_pending = slot->epoch;
            }
        }
    }
    // 完成后才能推进的安全水位
    uint64_t done;
    if (pending_count == 0) {
        // 环内没有任何在飞提交：所有已发出的提交都已完成，
        // 可以安全回收到当前代际
        done = g_push_epoch;
    } else if (lowest_pending <= 1) {
        done = 0;
    } else {
        done = lowest_pending - 1;
    }
    // 水位只增不减，避免因 fencing 乱序造成回退
    if (done > g_push_gpu_done_epoch) g_push_gpu_done_epoch = done;
    return g_push_gpu_done_epoch;
}

// 按「GPU 已完成」这个真实进度回收影子集合。
// 与旧的 push_shadow_reclaim_locked(计数窗口) 的区别：
//   旧：释放 epoch <= now - 4，假定 4 次提交后 GPU 一定读完了
//   新：释放 epoch <= gpu_done_epoch，只有 fence 明确 signal 过才释放
// 这样 GPU 落后多少帧都安全。调用方持 g_push_lock。
static void push_reclaim_completed_locked(void) {
    uint64_t done = push_poll_fences_locked();
    if (done <= 1) return;
    int before = g_push_shadow_count;
    push_shadow_reclaim_locked(done);
    if (push_trace_enabled()) {
        // 回收节奏：本次释放多少、还剩多少、GPU 到哪一代
        FCL_LOG("vkshim: TRACE reclaim gpu_done=%llu freed=%d remaining=%d",
                (unsigned long long) done, before - g_push_shadow_count, g_push_shadow_count);
    }
}

// 取一个空闲 fence slot；环满时全部 pending 则返回 NULL（调用方走兜底）。
// 调用方持 g_push_lock。
static struct push_fence_slot* push_fence_slot_locked(VkDevice device) {
    if (g_push_fence_disabled) return NULL;
    if (real.create_fence == NULL || real.get_fence_status == NULL) {
        g_push_fence_disabled = true;
        if (!g_push_fence_logged) {
            FCL_LOG("vkshim: fence procs missing, fallback to count-window reclaim");
            g_push_fence_logged = true;
        }
        return NULL;
    }
    // 找空闲 slot；从 next 开始轮转，避免总是挑到同一格
    for (int n = 0; n < PUSH_FENCE_RING; n++) {
        int idx = (g_push_fence_next + n) % PUSH_FENCE_RING;
        struct push_fence_slot* slot = &g_push_fences[idx];
        if (slot->pending) continue;
        slot->device = device;
        g_push_fence_next = (idx + 1) % PUSH_FENCE_RING;
        return slot;
    }
    return NULL;   // 环内全部 pending
}

// 影子集合分配：失败时按阶梯回收并重试。
// 原实现一次分配失败即永久降级（后续 push 全部丢弃、描述符变陈旧，最终 GPU 挂起
// 并报 VK semaphore 超时），这里保证分配路径一定能向前推进。
// 调用方持 g_push_lock
static VkDescriptorSet push_alloc_set_locked(VkDevice device, VkDescriptorSetLayout setLayout) {
    if (real.allocate_descriptor_sets == NULL) return VK_NULL_HANDLE;
    for (int attempt = 0; attempt < 4; attempt++) {
        VkDescriptorPool pool = push_pool_for_device_locked(device);
        if (pool == VK_NULL_HANDLE) return VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorPool = pool;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &setLayout;
        if (real.allocate_descriptor_sets(device, &alloc, &set) == VK_SUCCESS) return set;

        if (attempt == 0) {
            // 第一级：按保留窗口回收普通旧代际
            uint64_t keep = (g_push_epoch > PUSH_SHADOW_EPOCH_KEEP + 1)
                            ? g_push_epoch - PUSH_SHADOW_EPOCH_KEEP - 1
                            : 0;
            if (keep > 0) {
                push_shadow_reclaim_locked(keep);
            } else if (!g_push_submit_seen_logged) {
                // 提交从未被拦截：代际不推进，无法按窗口回收
                FCL_LOG("vkshim: pool exhausted but no submit intercepted (epoch=%llu, count=%d)",
                        (unsigned long long) g_push_epoch, g_push_shadow_count);
                g_push_submit_seen_logged = true;
            }
        } else if (attempt == 1) {
            // 第二级：等待 GPU 空闲后回收除当前代际外的全部集合。
            // 当前代际（正在录制的帧）不可释放，否则会造成 use-after-free
            if (real.device_wait_idle != NULL) real.device_wait_idle(device);
            if (g_push_epoch > 1) {
                push_shadow_reclaim_locked(g_push_epoch - 1);
            }
        } else {
            // 最后一级：GPU 已空闲，回收包含当前代际在内的全部集合。
            // 仅在无提交信号可用时走到这里，属保证不崩的最后手段
            if (real.device_wait_idle != NULL) real.device_wait_idle(device);
            push_shadow_reclaim_locked(g_push_epoch);
        }
    }
    return VK_NULL_HANDLE;
}

static VkResult shim_create_device(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                                   const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    ensure_instance_procs(physicalDevice);
    struct driver_mode mode = driver_mode_of(physicalDevice);
    if (!mode.translate && !mode.fns_emulated && !mode.divisor_liar && !mode.push_desc_emulated) {
        return real.create_device(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }

    bool extEnabled = false;
    bool khrEnabled = false;
    bool pushEnabled = false;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
        const char* name = pCreateInfo->ppEnabledExtensionNames[i];
        if (strcmp(name, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) == 0) {
            extEnabled = true;
        } else if (strcmp(name, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) == 0) {
            khrEnabled = true;
        } else if (strcmp(name, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0) {
            pushEnabled = true;
        }
    }
    // 谎报扩展必须从启用名单剥除：驱动没有该扩展名时设备创建直接报
    // VK_ERROR_EXTENSION_NOT_PRESENT（fillModeNonSolid 同理在下方剥位）
    bool stripDivisor = extEnabled && (mode.translate || mode.divisor_liar);
    bool stripPush = pushEnabled && mode.push_desc_emulated;
    bool addKhr = mode.translate && mode.add_khr && extEnabled && !khrEnabled;

    // fillModeNonSolid 模拟：应用因谎报而在启用列表中带上该能力位，真驱动会拒绝
    // 设备创建，须以副本剥除（pEnabledFeatures 可能与 pNext 链内 Features2 别名，
    // 统一改为指向自有副本）；pNext 链内的 Features2 原位改写，调用后恢复原值
    VkPhysicalDeviceFeatures patchedFeatures;
    bool featuresCopied = false;
    VkPhysicalDeviceFeatures2* chainedFeatures = NULL;
    VkBool32 chainedOriginalFillMode = VK_FALSE;
    if (mode.fns_emulated) {
        void* curr = (void*) pCreateInfo->pNext;
        while (curr != NULL) {
            VkBaseOutStructure* node = (VkBaseOutStructure*) curr;
            if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
                chainedFeatures = (VkPhysicalDeviceFeatures2*) node;
                break;
            }
            curr = node->pNext;
        }
        if (chainedFeatures != NULL && chainedFeatures->features.fillModeNonSolid == VK_TRUE) {
            chainedOriginalFillMode = VK_TRUE;
            chainedFeatures->features.fillModeNonSolid = VK_FALSE;
        }
        if (pCreateInfo->pEnabledFeatures != NULL && pCreateInfo->pEnabledFeatures->fillModeNonSolid == VK_TRUE &&
            pCreateInfo->pEnabledFeatures != (chainedFeatures != NULL ? &chainedFeatures->features : NULL)) {
            patchedFeatures = *pCreateInfo->pEnabledFeatures;
            patchedFeatures.fillModeNonSolid = VK_FALSE;
            featuresCopied = true;
        }
    }

    VkResult result;
    bool needPatch = stripDivisor || stripPush || addKhr || featuresCopied || (mode.translate && extEnabled);
    if (needPatch) {
        const char** names = NULL;
        uint32_t count = 0;
        if (stripDivisor || stripPush || addKhr) {
            names = malloc((pCreateInfo->enabledExtensionCount + 1) * sizeof(char*));
            if (names == NULL) return VK_ERROR_OUT_OF_HOST_MEMORY;
            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
                const char* name = pCreateInfo->ppEnabledExtensionNames[i];
                if (stripDivisor && strcmp(name, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) == 0) continue;
                if (stripPush && strcmp(name, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0) continue;
                names[count++] = name;
            }
            if (addKhr) names[count++] = VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
        }

        VkDeviceCreateInfo patched = *pCreateInfo;
        if (featuresCopied) patched.pEnabledFeatures = &patchedFeatures;
        if (names != NULL) {
            patched.ppEnabledExtensionNames = names;
            patched.enabledExtensionCount = count;
        }

if (mode.translate && extEnabled) {
        // EXT v1/v2 语义下 divisor 无需显式启用，而 KHR/核心要求 features 结构置位。
        // 两个特性位以驱动报告值为准：应用未提供节点时按查询结果补写，
        // 自带节点时把驱动不支持的位临时置回 VK_FALSE，调用后恢复
        VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR injected = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR,
                NULL,
                mode.divisor_feature ? VK_TRUE : VK_FALSE,
                mode.zero_divisor_feature ? VK_TRUE : VK_FALSE,
        };
        VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR* appFeatures =
                (VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR*)
                        chain_find(patched.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR);
        VkBool32 appDivisorOriginal = VK_FALSE;
        VkBool32 appZeroDivisorOriginal = VK_FALSE;
        void** restore = NULL;
        if (appFeatures != NULL) {
            if (!mode.divisor_feature && appFeatures->vertexAttributeInstanceRateDivisor == VK_TRUE) {
                appDivisorOriginal = VK_TRUE;
                appFeatures->vertexAttributeInstanceRateDivisor = VK_FALSE;
            }
            if (!mode.zero_divisor_feature && appFeatures->vertexAttributeInstanceRateZeroDivisor == VK_TRUE) {
                appZeroDivisorOriginal = VK_TRUE;
                appFeatures->vertexAttributeInstanceRateZeroDivisor = VK_FALSE;
            }
        } else {
            restore = chain_splice_tail((void**) &patched.pNext, &injected);
        }

        result = real.create_device(physicalDevice, &patched, pAllocator, pDevice);
        if (restore != NULL) *restore = NULL;
        if (appDivisorOriginal) appFeatures->vertexAttributeInstanceRateDivisor = VK_TRUE;
        if (appZeroDivisorOriginal) appFeatures->vertexAttributeInstanceRateZeroDivisor = VK_TRUE;
        } else {
            // 非 translate 形态不做特性注入，直接以已剥名单的副本创建
            result = real.create_device(physicalDevice, &patched, pAllocator, pDevice);
        }
        free(names);
    } else {
        VkDeviceCreateInfo patched = *pCreateInfo;
        if (featuresCopied) patched.pEnabledFeatures = &patchedFeatures;
        result = real.create_device(physicalDevice, &patched, pAllocator, pDevice);
    }

    // pNext 链内的 Features2 是应用内存，调用结束后恢复原值
    if (mode.fns_emulated && chainedFeatures != NULL && chainedOriginalFillMode == VK_TRUE &&
        pCreateInfo->pEnabledFeatures != &chainedFeatures->features) {
        chainedFeatures->features.fillModeNonSolid = VK_TRUE;
    }

    if (result == VK_SUCCESS && pDevice != NULL) {
        register_device_fns_emulation(*pDevice, mode.fns_emulated);
        if (mode.push_desc_emulated) register_device_push_emulation(*pDevice);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    if (!g_ready) return VK_ERROR_INCOMPATIBLE_DRIVER;
    VkResult result = real_create_instance(pCreateInfo, pAllocator, pInstance);
    if (result == VK_SUCCESS && pInstance != NULL) ensure_instance_procs(*pInstance);
    // 自诊断：实例创建后立即经真实加载器枚举一次，区分"游戏进程内 ICD 加载失败"与
    // "应用的枚举调用未经过 shim"
    if (result == VK_SUCCESS && real.enumerate_physical_devices != NULL) {
        uint32_t count = 0;
        VkResult probe = real.enumerate_physical_devices(*pInstance, &count, NULL);
        FCL_LOG("vkshim: self-probe vkEnumeratePhysicalDevices=%d count=%u", probe, count);
        if (probe == VK_SUCCESS && count > 0 && real.get_physical_device_properties != NULL) {
            VkPhysicalDevice pd;
            count = 1;
            if (real.enumerate_physical_devices(*pInstance, &count, &pd) == VK_SUCCESS) {
                VkPhysicalDeviceProperties properties;
                real.get_physical_device_properties(pd, &properties);
                FCL_LOG("vkshim: driver %s (apiVersion=0x%x)", properties.deviceName,
                        properties.apiVersion);
            }
        }
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
    if (real_destroy_instance != NULL) real_destroy_instance(instance, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char* pLayerName, uint32_t* pPropertyCount,
                                                                      VkExtensionProperties* pProperties) {
    if (!g_ready) return VK_ERROR_INCOMPATIBLE_DRIVER;
    return real_enumerate_instance_extension_properties(pLayerName, pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount,
                                                                  VkLayerProperties* pProperties) {
    if (!g_ready) return VK_ERROR_INCOMPATIBLE_DRIVER;
    return real_enumerate_instance_layer_properties(pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t* pApiVersion) {
    // 1.0 时代加载器未导出该函数，按其最高能力上报
    if (!g_ready || real_enumerate_instance_version == NULL) {
        if (pApiVersion != NULL) *pApiVersion = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }
    return real_enumerate_instance_version(pApiVersion);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!g_ready || pName == NULL) return NULL;
    // 全局命令一并返回包装导出：应用常经 gipa(NULL, ...) 而非 dlsym 获取它们
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction) &vkGetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction) &vkGetDeviceProcAddr;
    if (strcmp(pName, "vkCreateInstance") == 0) return (PFN_vkVoidFunction) &vkCreateInstance;
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return (PFN_vkVoidFunction) &vkEnumerateInstanceExtensionProperties;
    }
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) {
        return (PFN_vkVoidFunction) &vkEnumerateInstanceLayerProperties;
    }
    if (strcmp(pName, "vkEnumerateInstanceVersion") == 0) return (PFN_vkVoidFunction) &vkEnumerateInstanceVersion;
    if (instance != NULL) {
        if (strcmp(pName, "vkEnumeratePhysicalDevices") == 0) {
            return (PFN_vkVoidFunction) &shim_enumerate_physical_devices;
        } else if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
            return (PFN_vkVoidFunction) &shim_enumerate_device_extension_properties;
        } else if (strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0) {
            return (PFN_vkVoidFunction) &shim_get_physical_device_features;
        } else if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0) {
            return (PFN_vkVoidFunction) &shim_get_physical_device_features2;
        } else if (strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0) {
            return (PFN_vkVoidFunction) &shim_get_physical_device_features2_khr;
        } else if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0) {
            return (PFN_vkVoidFunction) &shim_get_physical_device_properties2;
        } else if (strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
            return (PFN_vkVoidFunction) &shim_get_physical_device_properties2_khr;
        } else if (strcmp(pName, "vkCreateDevice") == 0) {
            return (PFN_vkVoidFunction) &shim_create_device;
        } else if (strcmp(pName, "vkCreateGraphicsPipelines") == 0) {
            return (PFN_vkVoidFunction) &shim_create_graphics_pipelines;
        } else if (strcmp(pName, "vkCreateComputePipelines") == 0) {
            return (PFN_vkVoidFunction) &shim_create_compute_pipelines;
        } else if (strcmp(pName, "vkCreateDescriptorSetLayout") == 0) {
            return (PFN_vkVoidFunction) &shim_create_descriptor_set_layout;
        } else if (strcmp(pName, "vkCreatePipelineLayout") == 0) {
            return (PFN_vkVoidFunction) &shim_create_pipeline_layout;
        } else if (strcmp(pName, "vkDestroyPipelineLayout") == 0) {
            return (PFN_vkVoidFunction) &shim_destroy_pipeline_layout;
        } else if (strcmp(pName, "vkCmdPushDescriptorSetKHR") == 0) {
            return (PFN_vkVoidFunction) &shim_cmd_push_descriptor_set;
        } else if (strcmp(pName, "vkQueueSubmit") == 0) {
            return (PFN_vkVoidFunction) &shim_queue_submit;
        } else if (strcmp(pName, "vkQueueSubmit2") == 0) {
            return (PFN_vkVoidFunction) &shim_queue_submit2;
        } else if (strcmp(pName, "vkQueueSubmit2KHR") == 0) {
            return (PFN_vkVoidFunction) &shim_queue_submit2_khr;
        } else if (strcmp(pName, "vkGetDeviceQueue") == 0) {
            return (PFN_vkVoidFunction) &shim_get_device_queue;
        }
    }
    return real_get_instance_proc_addr(instance, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!g_ready || device == NULL || pName == NULL) return NULL;
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0) {
        return (PFN_vkVoidFunction) &shim_create_graphics_pipelines;
    }
    if (strcmp(pName, "vkCreateComputePipelines") == 0) {
        return (PFN_vkVoidFunction) &shim_create_compute_pipelines;
    }
    if (strcmp(pName, "vkCreateDescriptorSetLayout") == 0) {
        return (PFN_vkVoidFunction) &shim_create_descriptor_set_layout;
    }
    if (strcmp(pName, "vkCreatePipelineLayout") == 0) {
        return (PFN_vkVoidFunction) &shim_create_pipeline_layout;
    }
    if (strcmp(pName, "vkDestroyPipelineLayout") == 0) {
        return (PFN_vkVoidFunction) &shim_destroy_pipeline_layout;
    }
    if (strcmp(pName, "vkCmdPushDescriptorSetKHR") == 0) {
        return (PFN_vkVoidFunction) &shim_cmd_push_descriptor_set;
    }
    if (strcmp(pName, "vkQueueSubmit") == 0) {
        return (PFN_vkVoidFunction) &shim_queue_submit;
    }
    if (strcmp(pName, "vkQueueSubmit2") == 0) {
        return (PFN_vkVoidFunction) &shim_queue_submit2;
    }
    if (strcmp(pName, "vkQueueSubmit2KHR") == 0) {
        return (PFN_vkVoidFunction) &shim_queue_submit2_khr;
    }
    // vkGetDeviceQueue 是 device 级命令，多数应用经 gdpa 取；不在此处拦截会拿不到映射，
    // 导致 fence 环永远用不上、退回计数窗口
    if (strcmp(pName, "vkGetDeviceQueue") == 0) {
        return (PFN_vkVoidFunction) &shim_get_device_queue;
    }
    return real_get_device_proc_addr(device, pName);
}

static VkResult shim_enumerate_physical_devices(VkInstance instance, uint32_t* pPhysicalDeviceCount,
                                                VkPhysicalDevice* pPhysicalDevices) {
    ensure_instance_procs(instance);
    if (real.enumerate_physical_devices == NULL) {
        FCL_LOG("vkshim: vkEnumeratePhysicalDevices dropped, real proc unresolved");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult result = real.enumerate_physical_devices(instance, pPhysicalDeviceCount, pPhysicalDevices);
    FCL_LOG("vkshim: vkEnumeratePhysicalDevices -> %d count=%u", result,
            (result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceCount != NULL
                    ? *pPhysicalDeviceCount : 0);
    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDevices != NULL) {
        for (uint32_t i = 0; i < *pPhysicalDeviceCount; i++) {
            driver_mode_of(pPhysicalDevices[i]);
        }
    }
    return result;
}

static void shim_get_physical_device_properties2(VkPhysicalDevice physicalDevice,
                                                 VkPhysicalDeviceProperties2* pProperties) {
    if (real.get_physical_device_properties2 == NULL) return;
    translate_properties2(physicalDevice, pProperties, real.get_physical_device_properties2);
}

static void shim_get_physical_device_properties2_khr(VkPhysicalDevice physicalDevice,
                                                     VkPhysicalDeviceProperties2* pProperties) {
    if (real.get_physical_device_properties2_khr == NULL) return;
    translate_properties2(physicalDevice, pProperties,
                          (PFN_vkGetPhysicalDeviceProperties2) real.get_physical_device_properties2_khr);
}

static void shim_get_physical_device_features(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures* pFeatures) {
    if (real.get_physical_device_features == NULL || pFeatures == NULL) return;
    real.get_physical_device_features(physicalDevice, pFeatures);
    if (driver_mode_of(physicalDevice).fns_emulated) {
        pFeatures->fillModeNonSolid = VK_TRUE;
    }
}

// features2 链上补写谎报的 divisor 特性位（EXT/KHR sType 同值，按 sType 匹配）
static void patch_liar_divisor_features(VkPhysicalDeviceFeatures2* pFeatures, struct driver_mode mode) {
    if (!mode.divisor_liar || pFeatures == NULL) return;
    struct chain_node* node = (struct chain_node*) pFeatures->pNext;
    while (node != NULL) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR) {
            VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR* f =
                    (VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR*) node;
            f->vertexAttributeInstanceRateDivisor = mode.divisor_feature ? VK_TRUE : VK_FALSE;
            f->vertexAttributeInstanceRateZeroDivisor = VK_FALSE;
            break;
        }
        node = (struct chain_node*) node->pNext;
    }
}

static void shim_get_physical_device_features2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2* pFeatures) {
    if (real.get_physical_device_features2 == NULL || pFeatures == NULL) return;
    real.get_physical_device_features2(physicalDevice, pFeatures);
    struct driver_mode mode = driver_mode_of(physicalDevice);
    if (mode.fns_emulated) {
        pFeatures->features.fillModeNonSolid = VK_TRUE;
    }
    patch_liar_divisor_features(pFeatures, mode);
}

static void shim_get_physical_device_features2_khr(VkPhysicalDevice physicalDevice,
                                                   VkPhysicalDeviceFeatures2* pFeatures) {
    if (real.get_physical_device_features2 == NULL || pFeatures == NULL) return;
    real.get_physical_device_features2(physicalDevice, pFeatures);
    struct driver_mode mode = driver_mode_of(physicalDevice);
    if (mode.fns_emulated) {
        pFeatures->features.fillModeNonSolid = VK_TRUE;
    }
    patch_liar_divisor_features(pFeatures, mode);
}

// fillModeNonSolid 模拟的降级路径：线框/点填充管线统一改回 FILL，
// 牺牲线框视觉换取可运行性；push 模拟设备同时剥除管线的 push 标志
// （驱动不支持 VK_KHR_push_descriptor 时带标志创建会失败）
static VkResult shim_create_graphics_pipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
                                               const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                               const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines) {
    if (real.create_graphics_pipelines == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    ensure_instance_procs(device);
    bool fnsEmu = device_fns_emulated(device);
    bool pushEmu = device_push_emulated(device);
    if ((!fnsEmu && !pushEmu) || pCreateInfos == NULL || createInfoCount == 0) {
        return real.create_graphics_pipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator,
                                              pPipelines);
    }

    // 仅在存在非 FILL 光栅化状态或需剥除 push 标志时才复制改写；pNext 浅拷贝在调用期间有效
    VkGraphicsPipelineCreateInfo* patched = NULL;
    VkPipelineRasterizationStateCreateInfo** replaced = NULL;
    uint32_t replacedCount = 0;
    if (fnsEmu) {
        for (uint32_t i = 0; i < createInfoCount; i++) {
            const VkPipelineRasterizationStateCreateInfo* raster = pCreateInfos[i].pRasterizationState;
            if (raster != NULL && raster->polygonMode != VK_POLYGON_MODE_FILL) replacedCount++;
        }
    }
    if (replacedCount > 0 || pushEmu) {
        patched = malloc(createInfoCount * sizeof(VkGraphicsPipelineCreateInfo));
        replaced = replacedCount > 0 ? malloc(replacedCount * sizeof(VkPipelineRasterizationStateCreateInfo*)) : NULL;
        if (patched == NULL || (replacedCount > 0 && replaced == NULL)) {
            free(patched);
            free(replaced);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        memcpy(patched, pCreateInfos, createInfoCount * sizeof(VkGraphicsPipelineCreateInfo));
        uint32_t idx = 0;
        for (uint32_t i = 0; i < createInfoCount; i++) {
            if (pushEmu) patched[i].flags &= ~VK_PIPELINE_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            if (!fnsEmu) continue;
            const VkPipelineRasterizationStateCreateInfo* raster = patched[i].pRasterizationState;
            if (raster != NULL && raster->polygonMode != VK_POLYGON_MODE_FILL) {
                VkPipelineRasterizationStateCreateInfo* mod =
                        malloc(sizeof(VkPipelineRasterizationStateCreateInfo));
                if (mod == NULL) continue;
                *mod = *raster;
                mod->polygonMode = VK_POLYGON_MODE_FILL;
                replaced[idx++] = mod;
                patched[i].pRasterizationState = mod;
            }
        }
        replacedCount = idx;
    }

    VkResult result = real.create_graphics_pipelines(device, pipelineCache, createInfoCount,
                                                     patched != NULL ? patched : pCreateInfos, pAllocator,
                                                     pPipelines);
    if (patched != NULL) {
        for (uint32_t i = 0; i < replacedCount; i++) free(replaced[i]);
        free(replaced);
        free(patched);
    }
    return result;
}

static VkResult shim_create_compute_pipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
                                              const VkComputePipelineCreateInfo* pCreateInfos,
                                              const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines) {
    ensure_instance_procs(device);
    if (real.create_compute_pipelines == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    if (!device_push_emulated(device) || pCreateInfos == NULL || createInfoCount == 0) {
        return real.create_compute_pipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator,
                                             pPipelines);
    }
    VkComputePipelineCreateInfo* patched = malloc(createInfoCount * sizeof(VkComputePipelineCreateInfo));
    if (patched == NULL) return VK_ERROR_OUT_OF_HOST_MEMORY;
    memcpy(patched, pCreateInfos, createInfoCount * sizeof(VkComputePipelineCreateInfo));
    for (uint32_t i = 0; i < createInfoCount; i++) {
        patched[i].flags &= ~VK_PIPELINE_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    }
    VkResult result = real.create_compute_pipelines(device, pipelineCache, createInfoCount, patched, pAllocator,
                                                    pPipelines);
    free(patched);
    return result;
}

static VkResult shim_create_descriptor_set_layout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                                  const VkAllocationCallbacks* pAllocator,
                                                  VkDescriptorSetLayout* pSetLayout) {
    ensure_instance_procs(device);
    if (real.create_descriptor_set_layout == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    if (!device_push_emulated(device) || pCreateInfo == NULL ||
        (pCreateInfo->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) == 0) {
        return real.create_descriptor_set_layout(device, pCreateInfo, pAllocator, pSetLayout);
    }
    // push 布局标志在无该扩展的驱动上属未定义位，剥除后按常规集合布局创建（内容不变）
    VkDescriptorSetLayoutCreateInfo patched = *pCreateInfo;
    patched.flags = pCreateInfo->flags & ~VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    return real.create_descriptor_set_layout(device, &patched, pAllocator, pSetLayout);
}

static VkResult shim_create_pipeline_layout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo,
                                            const VkAllocationCallbacks* pAllocator, VkPipelineLayout* pPipelineLayout) {
    ensure_instance_procs(device);
    if (real.create_pipeline_layout == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult result = real.create_pipeline_layout(device, pCreateInfo, pAllocator, pPipelineLayout);
    if (result != VK_SUCCESS || pPipelineLayout == NULL || !device_push_emulated(device) || pCreateInfo == NULL) {
        return result;
    }
    if (pCreateInfo->setLayoutCount > MAX_PUSH_SETS_PER_LAYOUT) {
        FCL_LOG("vkshim: pipeline layout setCount %u exceeds push tracking limit, layout=%p",
                pCreateInfo->setLayoutCount, (void*) *pPipelineLayout);
        return result;
    }
    pthread_mutex_lock(&g_push_lock);
    if (g_push_layout_count < MAX_PUSH_LAYOUTS) {
        struct push_layout_entry* entry = &g_push_layouts[g_push_layout_count++];
        entry->layout = *pPipelineLayout;
        entry->device = device;
        entry->setCount = pCreateInfo->setLayoutCount;
        for (uint32_t i = 0; i < pCreateInfo->setLayoutCount; i++) {
            entry->setLayouts[i] = pCreateInfo->pSetLayouts[i];
        }
    } else {
        FCL_LOG("vkshim: push layout table full (%d), tracking disabled (layout=%p)", MAX_PUSH_LAYOUTS, (void*) *pPipelineLayout);
    }
    pthread_mutex_unlock(&g_push_lock);
    return result;
}

// vkDestroyPipelineLayout：回收布局登记，避免长生命周期应用把表填满
// （MC 26.2+ 的 renderpearl 管线会反复创建/销毁 pipeline layout）。
// 用末尾元素填补空洞，保持数组紧凑。影子集合已改为按代际回收，此处无需处理。
static void shim_destroy_pipeline_layout(VkDevice device, VkPipelineLayout pipelineLayout,
                                         const VkAllocationCallbacks* pAllocator) {
    ensure_instance_procs(device);
    if (pipelineLayout != VK_NULL_HANDLE) {
        pthread_mutex_lock(&g_push_lock);
        for (int i = 0; i < g_push_layout_count; i++) {
            if (g_push_layouts[i].layout == pipelineLayout) {
                g_push_layout_count--;
                if (i != g_push_layout_count) {
                    g_push_layouts[i] = g_push_layouts[g_push_layout_count];
                }
                break;
            }
        }
        pthread_mutex_unlock(&g_push_lock);
    }
    if (real.destroy_pipeline_layout != NULL) {
        real.destroy_pipeline_layout(device, pipelineLayout, pAllocator);
    }
}

// VK_KHR_push_descriptor 模拟：把 push 翻译为“更新影子集合 + 立即绑定”。
// 管线创建时已剥除 push 标志，驱动按普通描述符集读取，语义与常规更新+绑定等价；
// 线程：注册表操作在 g_push_lock 内完成，驱动调用同样持锁执行（游戏侧 push 单线程为主）
static void shim_cmd_push_descriptor_set(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
                                         VkPipelineLayout layout, uint32_t set, uint32_t descriptorWriteCount,
                                         const VkWriteDescriptorSet* pDescriptorWrites) {
    ensure_instance_procs(commandBuffer);
    // 查找布局登记（模拟设备专属）；未登记或未模拟 → 走原生直通
    VkDevice device = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_push_lock);
    for (int i = 0; i < g_push_layout_count; i++) {
        if (g_push_layouts[i].layout == layout) {
            device = g_push_layouts[i].device;
            if (set < g_push_layouts[i].setCount) setLayout = g_push_layouts[i].setLayouts[set];
            break;
        }
    }
    pthread_mutex_unlock(&g_push_lock);
    if (device == VK_NULL_HANDLE || !device_push_emulated(device) || setLayout == VK_NULL_HANDLE) {
        if (real.cmd_push_descriptor_set != NULL) {
            real.cmd_push_descriptor_set(commandBuffer, pipelineBindPoint, layout, set, descriptorWriteCount,
                                         pDescriptorWrites);
        } else {
            FCL_LOG("vkshim: push passthrough unavailable (layout=%p set=%u), dropped", (void*) layout, set);
        }
        return;
    }

    pthread_mutex_lock(&g_push_lock);
    if (g_push_shadow_count >= MAX_PUSH_SHADOWS) {
        // 表满：先回收上一代之前的，仍不足则回收所有非当前代际的旧集合
        push_shadow_reclaim_locked(g_push_epoch > 1 ? g_push_epoch - 1 : 1);
        if (g_push_shadow_count >= MAX_PUSH_SHADOWS) push_shadow_reclaim_locked(g_push_epoch);
        if (g_push_shadow_count >= MAX_PUSH_SHADOWS && !g_push_overflow_logged) {
            FCL_LOG("vkshim: push shadow table overflow (%d), forcing reclaim", MAX_PUSH_SHADOWS);
            g_push_overflow_logged = true;
        }
    }
    // 每次 push 独占一个集合：驱动在执行命令缓冲时才读描述符，
    // 复用同一集合会让后续 push 覆盖先前内容，导致同一帧所有 draw 读到同一份数据
    VkDescriptorSet shadow = push_alloc_set_locked(device, setLayout);
    if (shadow == VK_NULL_HANDLE && !g_push_alloc_fail_logged) {
        FCL_LOG("vkshim: shadow set alloc failed after reclaim (epoch=%llu, count=%d, layout=%p set=%u)",
                (unsigned long long) g_push_epoch, g_push_shadow_count, (void*) layout, set);
        g_push_alloc_fail_logged = true;
    }
    if (shadow != VK_NULL_HANDLE && g_push_shadow_count < MAX_PUSH_SHADOWS) {
        struct push_shadow_entry* entry = &g_push_shadows[g_push_shadow_count++];
        entry->shadow = shadow;
        entry->device = device;
        entry->epoch = g_push_epoch;
    }
    if (push_trace_enabled()) {
        // 每次 push 的完整现场：布局、集合槽位、写入数、代际、当前活跃数
        FCL_LOG("vkshim: TRACE push layout=%p set=%u writes=%u shadow=%p epoch=%llu live=%d",
                (void*) layout, set, descriptorWriteCount, (void*) shadow,
                (unsigned long long) g_push_epoch, g_push_shadow_count);
    }

    if (shadow != VK_NULL_HANDLE && real.update_descriptor_sets != NULL &&
        real.cmd_bind_descriptor_sets != NULL && descriptorWriteCount > 0 && pDescriptorWrites != NULL) {
        VkWriteDescriptorSet* writes = malloc(descriptorWriteCount * sizeof(VkWriteDescriptorSet));
        if (writes != NULL) {
            memcpy(writes, pDescriptorWrites, descriptorWriteCount * sizeof(VkWriteDescriptorSet));
            for (uint32_t i = 0; i < descriptorWriteCount; i++) writes[i].dstSet = shadow;
            real.update_descriptor_sets(device, descriptorWriteCount, writes, 0, NULL);
            free(writes);
            real.cmd_bind_descriptor_sets(commandBuffer, pipelineBindPoint, layout, set, 1, &shadow, 0, NULL);
        }
    } else if (shadow == VK_NULL_HANDLE) {
        FCL_LOG("vkshim: push emulation degraded (layout=%p set=%u)", (void*) layout, set);
    }
    pthread_mutex_unlock(&g_push_lock);
}

// vkGetDeviceQueue：登记 queue → device 映射后直通。
// 这是 fence 驱动回收能工作的前提——vkQueueSubmit 只给 queue 句柄。
static void shim_get_device_queue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                                  VkQueue* pQueue) {
    ensure_instance_procs(device);
    if (real.get_device_queue == NULL) {
        if (pQueue != NULL) *pQueue = VK_NULL_HANDLE;
        return;
    }
    real.get_device_queue(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue != NULL && *pQueue != VK_NULL_HANDLE) {
        pthread_mutex_lock(&g_push_lock);
        push_register_queue_locked(*pQueue, device);
        pthread_mutex_unlock(&g_push_lock);
    }
}

// 推进影子集合代际，并返回本次提交应使用的 fence。
//
// 历史问题（本次修复的核心）：
// 旧实现在推进代际时按「提交次数」窗口回收（now - 4），
// 隐含假设"提交 4 次后 GPU 一定已执行完最早那代"。
// 但提交次数与 GPU 完成进度之间没有必然关系：GPU 落后时（实测有
// "Running 2020ms or 6~40 ticks behind"），4 次提交可能对应同一个仍在
// 执行的命令缓冲。此时 vkFreeDescriptorSets 会把 GPU 还在读取的集合
// 归还池中，下一次 allocate 复用同一块内存 → 描述符内容被覆盖 →
// 同步失效 → vkQueueSubmit 等信号量 5 秒超时（实测崩溃点）。
//
// 现在的做法：回收只依据 fence 的完成信号；拿不到 fence 时才退回
// 一个远大于旧值的保守计数窗口。
//
// 返回值语义：
//   - 应用传了 fence：原样返回该 fence（Vulkan 只允许一个 fence，
//     不能覆盖，否则应用永远等不到 signal）。该 fence 归应用所有，
//     本 shim 只轮询不 reset。
//   - 应用没传 fence：返回本 shim 自建的 fence，调用方必须把它传给
//     real.queue_submit，否则它永远不会 signal，回收会停摆。
//     这种情况等价于给每次提交附一个 fence，代价可忽略。
//   - fence 不可用（proc 缺失/创建失败）：返回 VK_NULL_HANDLE，
//     回收退回计数窗口。
static VkFence push_advance_epoch(VkDevice device, VkFence appFence) {
    pthread_mutex_lock(&g_push_lock);
    g_push_epoch++;

    VkFence useFence = VK_NULL_HANDLE;
    bool usedFence = false;
    if (device != VK_NULL_HANDLE) {
        struct push_fence_slot* slot = push_fence_slot_locked(device);
        if (slot != NULL) {
            if (appFence != VK_NULL_HANDLE) {
                // 复用应用 fence：只轮询，绝不 reset/销毁（归应用所有）。
                // 应用若对同一 fence 连续提交多次，fence 会在全部完成后才
                // signal，我们把多个代际一起标记完成仍然安全（保守方向）。
                slot->fence = appFence;
                slot->owned = false;
                useFence = appFence;
            } else {
                // 自建 fence：必须由调用方传给 vkQueueSubmit 才会 signal。
                // owned=true 表示完成态后由本 shim reset，供环内复用
                if (slot->fence == VK_NULL_HANDLE) {
                    VkFenceCreateInfo ci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
                    if (real.create_fence == NULL ||
                        real.create_fence(device, &ci, NULL, &slot->fence) != VK_SUCCESS) {
                        slot->fence = VK_NULL_HANDLE;
                    }
                }
                if (slot->fence != VK_NULL_HANDLE) {
                    slot->owned = true;
                    useFence = slot->fence;
                }
            }
            if (slot->fence != VK_NULL_HANDLE) {
                slot->epoch = g_push_epoch;
                slot->pending = true;
                usedFence = true;
            }
        }
    }

    if (usedFence) {
        // 正常路径：只回收 fence 已明确 signal 的代际
        push_reclaim_completed_locked();
    } else if (device != VK_NULL_HANDLE && !g_push_fence_disabled) {
        // fence 环满（32 个提交全部在飞）。这说明 GPU 严重积压，
        // 此时用计数窗口非常危险——那些代际的集合可能真的还在被读。
        // 因此这里不回收，宁可让 live 涨上去（池上限 131072，
        // 实测峰值 795，即使完全不回收也能撑很久）。
        // 只在 live 逼近池上限时才用设备空闲作为最后手段。
        if (g_push_shadow_count > (MAX_PUSH_SHADOWS * 9 / 10)) {
            if (real.device_wait_idle != NULL) {
                // 必须解锁后等待，否则会与渲染线程的其它 vkshim 入口死锁
                pthread_mutex_unlock(&g_push_lock);
                real.device_wait_idle(device);
                pthread_mutex_lock(&g_push_lock);
                // 等 GPU 空闲后所有 fence 必然已完成，重新轮询
                push_poll_fences_locked();
                push_shadow_reclaim_locked(g_push_gpu_done_epoch);
                if (!g_push_overflow_logged) {
                    FCL_LOG("vkshim: fence ring saturated, forced device idle reclaim "
                            "(epoch=%llu live=%d)",
                            (unsigned long long) g_push_epoch, g_push_shadow_count);
                    g_push_overflow_logged = true;
                }
            }
        }
    } else {
        // 真正的兜底：拿不到任何 fence 信号（proc 缺失 / 创建失败 / queue 未登记）。
        // 窗口取 64（旧值为 4），按 60fps 约覆盖 1 秒
        uint64_t stale = (g_push_epoch > PUSH_SHADOW_EPOCH_KEEP_FALLBACK + 1)
                         ? g_push_epoch - PUSH_SHADOW_EPOCH_KEEP_FALLBACK - 1
                         : 0;
        if (stale > 0) push_shadow_reclaim_locked(stale);
        if (!g_push_fence_logged) {
            FCL_LOG("vkshim: no fence signal available, using count window %d",
                    PUSH_SHADOW_EPOCH_KEEP_FALLBACK);
            g_push_fence_logged = true;
        }
    }

    // 每 256 次提交打印一次水位，便于按实测校准容量
    if (g_push_epoch % 256 == 0) {
        FCL_LOG("vkshim: push watermark epoch=%llu live=%d gpu_done=%llu",
                (unsigned long long) g_push_epoch, g_push_shadow_count,
                (unsigned long long) g_push_gpu_done_epoch);
    }
    pthread_mutex_unlock(&g_push_lock);
    return useFence;
}

VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit(VkQueue queue, uint32_t submitCount,
                                                 const VkSubmitInfo* pSubmits, VkFence fence) {
    if (real.queue_submit == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_push_submit_hook_logged) {
        FCL_LOG("vkshim: vkQueueSubmit intercepted, fence-driven reclaim active");
        g_push_submit_hook_logged = true;
    }
    // queue → device 映射在建 fence 时需要；未登记时返回 NULL 走兜底
    VkFence useFence = push_advance_epoch(push_device_for_queue(queue), fence);
    return real.queue_submit(queue, submitCount, pSubmits, useFence);
}

VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit2(VkQueue queue, uint32_t submitCount,
                                                  const void* pSubmits, VkFence fence) {
    if (real.queue_submit2 == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    VkFence useFence = push_advance_epoch(push_device_for_queue(queue), fence);
    return real.queue_submit2(queue, submitCount, pSubmits, useFence);
}

VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit2_khr(VkQueue queue, uint32_t submitCount,
                                                      const void* pSubmits, VkFence fence) {
    if (real.queue_submit2_khr == NULL) {
        // 驱动只提供核心名时回落，避免直通失败
        return shim_queue_submit2(queue, submitCount, pSubmits, fence);
    }
    VkFence useFence = push_advance_epoch(push_device_for_queue(queue), fence);
    return real.queue_submit2_khr(queue, submitCount, pSubmits, useFence);
}