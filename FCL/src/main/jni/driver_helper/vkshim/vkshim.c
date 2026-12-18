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
// 三、驱动缺失 VK_KHR_push_descriptor（Mali blob 常缺，与 divisor 同批补齐）：
//   1. vkEnumerateDeviceExtensionProperties 补报该扩展名；
//   2. vkCreateDevice / vkCreateGraphicsPipelines / vkCreateComputePipelines /
//      vkCreateDescriptorSetLayout / vkCreatePipelineLayout 剥除 push 标志与扩展名，
//      管线布局登记进跟踪表（vkDestroyPipelineLayout 时回收）；
//   3. vkCmdPushDescriptorSetKHR 以影子描述符集模拟：每次 push 独立分配一份集合、
//      写入后立即 vkCmdBindDescriptorSets，按 vkQueueSubmit 推进的代际批量回收。
//   可用环境变量：VKSHIM_PUSH_EMU=0 关闭模拟，VKSHIM_PUSH_KEEP=<n> 调保留窗口。
// 编译：fordebug（debuggable）变体由 CMakeLists 对 Debug 配置显式 -O3
// （AGP 默认 Debug 为 -O0，本文件在每帧提交路径上被高频调用）。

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
    // 诊断记录：Mali blob 实测确实不报这三项（G715 上 104 个扩展，三项全无），
    // 此时启用模拟是正确行为。记录扩展数便于区分“驱动真缺”与“加载到了非目标库”。
    if (!hasExt && !hasKHR && !hasPush) {
        FCL_LOG("vkshim: driver reports %u extensions, none of divisor/push -> emulation on", count);
    }
    free(list);

    mode.push_desc_emulated = !hasPush;
    // 运行时可关闭模拟：VKSHIM_PUSH_EMU=0 时不谎报 VK_KHR_push_descriptor，
    // 应用（如 MC 的 renderpearl 后端）会走自身普通描述符集路径。
    // 用途：A/B 对照，以及模拟出问题时的紧急兜底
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
    }
    pthread_mutex_unlock(&g_lock);
}

static void __attribute__((constructor)) vkshim_init(void) {
    // 测试与诊断用：允许指定被包装的加载器路径
    const char* overridePath = getenv("VKSHIM_LOADER_PATH");
    const char* path = (overridePath != NULL && overridePath[0] != '\0') ? overridePath
                                                                         : SYSTEM_VULKAN_LOADER_PATH;
    // 用绝对路径是刻意的：只包装系统加载器，不受 LD_LIBRARY_PATH 中
    // 的自定义 libvulkan.so（如 Turnip / Mesa 插件目录）影响，避免加载到错误的库。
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
//
// 【2026-12-08 修订】窗口最终定为 32，并修掉回收的 O(n) 热点。
//
// 原值 4 在 GPU 严重落后时不足：日志里有
// "Can't keep up! Running 2020ms or 40 ticks behind"，
// CPU 已提交数十帧而 GPU 才推进一帧，此时「提交 4 次」远不足以
// 覆盖一个仍在执行的命令缓冲，导致释放 GPU 正在读取的集合，
// 最终报 VK semaphore 超时挂死。
//
// 实测（Mali-G715）约 83 个集合/代（live/keep ≈ 2.6），故 32 代约 2600 个，
// 表上限 65536 与池 maxSets=131072 都有充裕余量。
// 【2026-12-17 实测（MC 26.3 挂机 + 旁观穿墙 ~33 分钟，51200 次提交）】
// live 均值约 2100、峰值 3085（< PUSH_SHADOW_SOFT_CAP 4096），批处理回收后回落 30~45%。
// 曾评估提到 128，但那是基于「模拟本不该启用」的错误前提；
// Mali blob 确实缺 push_descriptor，模拟必须存在，此时放大窗口只会抬高内存与回收成本。
#define PUSH_SHADOW_EPOCH_KEEP 32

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
// 最近一次命中的布局表下标：push 调用高度集中在少数 layout 上，
// 命中时免去对最多 4096 项的线性扫描（命中判定带 layout 指针相等校验）
static int g_push_last_layout_index = -1;
static struct push_shadow_entry g_push_shadows[MAX_PUSH_SHADOWS];
static int g_push_shadow_count;
static uint64_t g_push_epoch = 1;
static bool g_push_overflow_logged;
static bool g_push_alloc_fail_logged;
static bool g_push_submit_seen_logged;
static bool g_push_submit_hook_logged;

// 运行时可调参数（读环境变量，惰性初始化，首次使用时求值）
//   VKSHIM_PUSH_EMU=0     完全关闭 push descriptor 模拟（走应用自身 fallback）
//   VKSHIM_PUSH_KEEP=<n>  保留代际窗口（默认 PUSH_SHADOW_EPOCH_KEEP）
static uint32_t g_push_keep = PUSH_SHADOW_EPOCH_KEEP;
// 用 pthread_once 保证只初始化一次：推送路径可能在多个提交线程上并发进入，
// 早期的 "if (flag) return; flag = true;" 写法存在数据竞争（未定义行为）。
static pthread_once_t g_push_params_once = PTHREAD_ONCE_INIT;

// 全局快捷开关：只要还没有任何设备开启 push 模拟，
// shim_cmd_push_descriptor_set 就可以不加锁、不扫 4096 项布局表，直接直通。
// 这是关键优化：驱动原生支持 push_descriptor 时（本机情况），
// 原实现仍会对每一次 push 做一次持锁全表扫描，白白消耗 CPU。
static int g_push_any_emulated;

static void push_params_init_impl(void) {
    const char* keep = getenv("VKSHIM_PUSH_KEEP");
    if (keep != NULL && keep[0] != '\0') {
        long v = strtol(keep, NULL, 10);
        // 夹在 [2, 4096]：小于 2 起不到保护作用，过大会让 live 涨到表上限
        if (v >= 2 && v <= 4096) {
            g_push_keep = (uint32_t) v;
        } else {
            FCL_LOG("vkshim: VKSHIM_PUSH_KEEP=%ld out of range [2,4096], ignored", v);
        }
    }
    FCL_LOG("vkshim: push keep window = %u (env VKSHIM_PUSH_KEEP)", g_push_keep);
}

static void push_params_init_once(void) {
    pthread_once(&g_push_params_once, push_params_init_impl);
}

static void register_device_push_emulation(VkDevice device) {
    pthread_mutex_lock(&g_push_lock);
    bool registered = false;
    for (int i = 0; i < g_push_device_count; i++) {
        if (g_push_devices[i] == device) registered = true;
    }
    if (!registered && g_push_device_count < MAX_PUSH_DEVICES) {
        // 先写数据再发布计数，保证无锁读者不会看到未初始化的条目
        g_push_devices[g_push_device_count] = device;
        __atomic_store_n(&g_push_device_count, g_push_device_count + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_push_any_emulated, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_push_lock);
}

// 热路快查：设备登记后数组只读（只在 createDevice 时追加），
// 因此读路径无需持锁。原实现每次 push 都要加锁扫表，
// 在每秒数千次 push 的场景下会与渲染线程反复争锁。
// 用 __atomic 读取计数，避免数据竞争导致的误判。
static bool device_push_emulated(VkDevice device) {
    int n = __atomic_load_n(&g_push_device_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < MAX_PUSH_DEVICES; i++) {
        if (g_push_devices[i] == device) return true;
    }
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

// 单次 vkFreeDescriptorSets 合并归还的最大集合数（避免占过多栈空间）
#define MAX_PUSH_SETS_PER_FREE 64

// 影子集合总数的柔性上限：超过就按集合数紧缩回收窗口。
// 实测 MC 26.3 每代约 60 个影子集合：批处理回收下 live 在 keep~2·keep 间
// 波动（32~64 代 ≈ 1900~3800 个），取 4096 作为上限，仍远低于表上限
// 65536 与池 maxSets=131072。旧值 2048 是按「每代 146」的旧数据定的，
// 在批处理窗口未满时就会触发窗口减半。
// 2026-12-17 实测（MC 26.3，51200 次提交）live 均值约 2100、峰值 3085，未触上限。
#define PUSH_SHADOW_SOFT_CAP 4096

// 释放 epoch <= keep_epoch 的影子集合，把空间还回池（调用方持 g_push_lock）
//
// ⚠ 已知限制（重要，勿误认为此路径是同步安全的）：
// 本函数按「提交代际」推断某代影子集合是否仍可能被 GPU 引用，这是启发式，
// 而非同步。规范上正确做法是用 VkFence / timeline semaphore 精确追踪每个
// 集合最后一次被提交使用的时间点（参见历史提交 6f028f2b 的尝试，因驱动兼容
// 问题在 c3ef1f6c 回退）。因此存在一个理论窗口：若应用跨多帧复用同一个
// command buffer，且该 buffer 引用了早于 keep 窗口的集合，则可能读到已释放
// 的描述符集合。默认 keep=32 代（约 0.5~1 秒）在实践中足以覆盖常见提交延迟。
// 若要彻底修正，需引入基于 fence 的精确生命周期管理，不要仅调大 keep。
//
// 表按 epoch 升序追加（g_push_epoch 单调递增），因此待回收项必然是数组前缀。
// 原实现逐条 swap-remove 会打乱这个顺序、且每次都要扫完整张表；
// 这里改为「截断前缀 + 尾部前移」：扫描只覆盖真正被释放的那一段，
// 并把同一设备上的相邻集合合并成一次 vkFreeDescriptorSets 调用，
// 显著减少每帧的驱动调用次数与锁内工作量。
static void push_shadow_reclaim_locked(uint64_t keep_epoch) {
    if (real.free_descriptor_sets == NULL) return;
    int n = 0;
    while (n < g_push_shadow_count && g_push_shadows[n].epoch <= keep_epoch) n++;
    if (n == 0) return;
    int i = 0;
    while (i < n) {
        VkDevice dev = g_push_shadows[i].device;
        VkDescriptorPool pool = push_pool_for_device_locked(dev);
        int j = i;
        while (j < n && g_push_shadows[j].device == dev) j++;
        if (pool != VK_NULL_HANDLE) {
            int k = i;
            while (k < j) {
                int take = j - k;
                if (take > MAX_PUSH_SETS_PER_FREE) take = MAX_PUSH_SETS_PER_FREE;
                VkDescriptorSet sets[MAX_PUSH_SETS_PER_FREE];
                for (int t = 0; t < take; t++) sets[t] = g_push_shadows[k + t].shadow;
                real.free_descriptor_sets(dev, pool, (uint32_t) take, sets);
                k += take;
            }
        }
        i = j;
    }
    int remain = g_push_shadow_count - n;
    if (remain > 0) {
        memmove(&g_push_shadows[0], &g_push_shadows[n], (size_t) remain * sizeof(g_push_shadows[0]));
    }
    g_push_shadow_count = remain;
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
            uint64_t keep = (g_push_epoch > g_push_keep + 1)
                            ? g_push_epoch - g_push_keep - 1
                            : 0;
            if (keep > 0) {
                push_shadow_reclaim_locked(keep);
            } else if (!g_push_submit_seen_logged) {
                // 提交从未被拦截：代际不推进，无法按窗口回收
                FCL_LOG("vkshim: pool exhausted but no submit intercepted (epoch=%llu, count=%d)",
                        (unsigned long long) g_push_epoch, g_push_shadow_count);
                g_push_submit_seen_logged = true;
            }
            // 兼容窗口内仍满：紧缩到窗口的一半再回收一次，
            // 避免直接落到让 GPU 停顿的第二级
            if (g_push_shadow_count >= (int) (MAX_PUSH_SHADOWS / 2) && g_push_epoch > g_push_keep / 2 + 1) {
                push_shadow_reclaim_locked(g_push_epoch - g_push_keep / 2 - 1);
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
        }
    }
    return real_get_instance_proc_addr(instance, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!g_ready || device == NULL || pName == NULL) return NULL;
    // 与 push 模拟相关的几个入口只在真正需要模拟时才包装；
    // 未模拟时回落到真驱动指针，彻底消除渲染热路径上的跳转与相关锁开销。
    // 注意不能提前返回 real 的 vkGetDeviceProcAddr 本身：仍需包装
    // vkCreateDescriptorSetLayout / vkCreatePipelineLayout（建立布局登记）与
    // vkQueueSubmit（推进代际），否则后续转为模拟时会丢失钩子。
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
    // 无任何设备开启模拟（驱动原生支持）：直接直通，
    // 不加锁、不扫表。这是热路径上最重要的一次快捷判断。
    if (!__atomic_load_n(&g_push_any_emulated, __ATOMIC_ACQUIRE)) {
        if (real.cmd_push_descriptor_set != NULL) {
            real.cmd_push_descriptor_set(commandBuffer, pipelineBindPoint, layout, set, descriptorWriteCount,
                                         pDescriptorWrites);
        }
        return;
    }
    // 查找布局登记（模拟设备专属）；未登记或未模拟 → 走原生直通。
    // 原实现先加锁查表、解锁判断、再加锁分配，每次 push 两次持锁；
    // 且两次持锁之间 layout 可能被销毁（TOCTOU）。合并为一次持锁：
    // 查表、校验与影子集合分配都在同一把锁内完成。
    VkDevice device = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_push_lock);
    int hit = -1;
    // 快路：上一次命中的布局（push 调用集中于少数 layout）
    // 索引可能因 vkDestroyPipelineLayout 的 swap-remove 失效，故必须校验布局相等
    if (g_push_last_layout_index >= 0 && g_push_last_layout_index < g_push_layout_count &&
        g_push_layouts[g_push_last_layout_index].layout == layout) {
        hit = g_push_last_layout_index;
    }
    if (hit < 0) {
        for (int i = 0; i < g_push_layout_count; i++) {
            if (g_push_layouts[i].layout == layout) {
                hit = i;
                break;
            }
        }
    }
    if (hit >= 0) {
        device = g_push_layouts[hit].device;
        if (set < g_push_layouts[hit].setCount) setLayout = g_push_layouts[hit].setLayouts[set];
        g_push_last_layout_index = hit;
    }
    if (device == VK_NULL_HANDLE || !device_push_emulated(device) || setLayout == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_push_lock);
        if (real.cmd_push_descriptor_set != NULL) {
            real.cmd_push_descriptor_set(commandBuffer, pipelineBindPoint, layout, set, descriptorWriteCount,
                                         pDescriptorWrites);
        } else {
            FCL_LOG("vkshim: push passthrough unavailable (layout=%p set=%u), dropped", (void*) layout, set);
        }
        return;
    }
    // 以下仍持 g_push_lock（上面校验通过后未解锁）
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

    // 锁外才做驱动调用：update/bind 不需要我们的锁（它们只碰驱动内部状态），
    // 而 g_push_lock 还要保护影子表与回收路径。把它们放在锁内会让渲染线程
    // 在驱动内部锁上等待的同时阻塞 collect 线程。
    pthread_mutex_unlock(&g_push_lock);

    if (shadow != VK_NULL_HANDLE && real.update_descriptor_sets != NULL &&
        real.cmd_bind_descriptor_sets != NULL && descriptorWriteCount > 0 && pDescriptorWrites != NULL) {
        // 热路径不再 malloc：常见写入数极小（MC 多为 1~8），用栈缓冲覆盖。
        // 原实现每次 push 都 malloc+free 一次，每秒数千次堆分配器锁竞争。
        enum { PUSH_WRITES_STACK = 32 };
        VkWriteDescriptorSet stackWrites[PUSH_WRITES_STACK];
        VkWriteDescriptorSet* writes = stackWrites;
        VkWriteDescriptorSet* heap = NULL;
        if (descriptorWriteCount > PUSH_WRITES_STACK) {
            heap = malloc(descriptorWriteCount * sizeof(VkWriteDescriptorSet));
            if (heap == NULL) {
                FCL_LOG("vkshim: push emulation degraded (layout=%p set=%u)", (void*) layout, set);
                return;
            }
            writes = heap;
        }
        memcpy(writes, pDescriptorWrites, descriptorWriteCount * sizeof(VkWriteDescriptorSet));
        for (uint32_t i = 0; i < descriptorWriteCount; i++) writes[i].dstSet = shadow;
        real.update_descriptor_sets(device, descriptorWriteCount, writes, 0, NULL);
        if (heap != NULL) free(heap);
        real.cmd_bind_descriptor_sets(commandBuffer, pipelineBindPoint, layout, set, 1, &shadow, 0, NULL);
    } else if (shadow == VK_NULL_HANDLE) {
        FCL_LOG("vkshim: push emulation degraded (layout=%p set=%u)", (void*) layout, set);
    }
}

// 推进影子集合代际并回收超出保留窗口的旧集合。
// 集合在被提交中的命令缓冲引用期间不可释放，故按提交次数保留若干代作为安全窗口。
//
// 回收采用「按代际批处理」：push_shadow_reclaim_locked 的代价有两部分——
// 扫过过期前缀 + memmove 整个剩余表（O(live)），以及一次 vkFreeDescriptorSets。
// 旧的高水位门控按集合数判定，阈值 keep*1.5=48 远小于实测 live（均值 ~2100），
// 条件实际恒真，等于每次 submit 都整表 memmove 并逐代 free。
// 改为每累积 keep/4 代才回收一次：memmove/free 频率降 8 倍，
// live 上界从 keep+1 代放宽到 keep + keep/4 代，仍在 1.5×keep 高水位内。
static void push_advance_epoch(void) {
    // 无设备开启模拟时没有任何影子集合需要按代际回收，
    // 直接返回。否则每次 submit 都要获取全局锁并做一次比较，
    // 在 30~60 次/秒的提交频率下完全是白白消耗（且与渲染线程争锁）。
    if (!__atomic_load_n(&g_push_any_emulated, __ATOMIC_ACQUIRE)) return;
    push_params_init_once();
    pthread_mutex_lock(&g_push_lock);
    g_push_epoch++;
    uint64_t stale = (g_push_epoch > g_push_keep + 1)
                     ? g_push_epoch - g_push_keep - 1
                     : 0;

    // 保留窗口有两个维度：代际数（覆盖 GPU 延迟）与集合总数（控制内存与驱动开销）。
    // 每累积 keep/4 代未回收的过期集合才扫一次（批处理）；
    // 超过柔性上限时立即回收并把窗口紧缩到一半，用来压住「某一代特别大」导致的 live 膨胀。
    uint64_t reclaim_span = g_push_keep / 4;
    if (reclaim_span == 0) reclaim_span = 1;
    bool due = stale > 0 && (stale % reclaim_span) == 0;
    bool over_cap = (uint32_t) g_push_shadow_count > PUSH_SHADOW_SOFT_CAP;
    if (stale > 0 && (due || over_cap)) {
        uint64_t target = stale;
        if (over_cap && g_push_epoch > g_push_keep / 2 + 1) {
            uint64_t tighter = g_push_epoch - g_push_keep / 2 - 1;
            if (tighter > target) target = tighter;
        }
        if (target > 0) push_shadow_reclaim_locked(target);
    }
    // 每 256 次提交打印一次水位，用于按实测校准池容量与保留窗口
    if (g_push_epoch % 256 == 0) {
        FCL_LOG("vkshim: push watermark epoch=%llu live=%d keep=%u",
                (unsigned long long) g_push_epoch, g_push_shadow_count, g_push_keep);
    }
    pthread_mutex_unlock(&g_push_lock);
}

VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit(VkQueue queue, uint32_t submitCount,
                                                 const VkSubmitInfo* pSubmits, VkFence fence) {
    if (real.queue_submit == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_push_submit_hook_logged) {
        FCL_LOG("vkshim: vkQueueSubmit intercepted, epoch advancing");
        g_push_submit_hook_logged = true;
    }
    push_advance_epoch();
    return real.queue_submit(queue, submitCount, pSubmits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit2(VkQueue queue, uint32_t submitCount,
                                                  const void* pSubmits, VkFence fence) {
    if (real.queue_submit2 == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    push_advance_epoch();
    return real.queue_submit2(queue, submitCount, pSubmits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL shim_queue_submit2_khr(VkQueue queue, uint32_t submitCount,
                                                      const void* pSubmits, VkFence fence) {
    if (real.queue_submit2_khr == NULL) {
        // 驱动只提供核心名时回落，避免直通失败
        return shim_queue_submit2(queue, submitCount, pSubmits, fence);
    }
    push_advance_epoch();
    return real.queue_submit2_khr(queue, submitCount, pSubmits, fence);
}