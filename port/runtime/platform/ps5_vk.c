// (ps5) Vulkan without a loader. On the console RADV is linked into the title and exports only the ICD
// entry point vk_icdGetInstanceProcAddr, while the runtime calls vkXxx by name as against libvulkan. Each name here is a
// jump through a pointer that vkCreateInstance fills from RADV.
//
// - Mesa answers an instance-level lookup of a device command with its dispatching trampoline, so one table serves every
//   device. Each new instance looks every name up again and keeps what it finds: one that did not enable an extension
//   leaves the earlier pointer in place.
// - Until it is found, a name points at a stub that ends the process naming it, never at null.
// - The jumps keep the caller's registers and stack as they are: they work for any signature.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <vulkan/vulkan.h>

void rt_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));   // cpu/dispatch.h (not included: it pulls in the CPU headers)

PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);   // RADV, linked in

__attribute__((used, noreturn)) static void vk_ps5_missing(const char *name) {
    rt_fatal("vk: %s was called before RADV gave its address (no instance, or no instance enabled it)", name);
}

// Per name: the stub (it names the command and ends the process), the pointer that starts at it, the exported jump.
#define VK_PS5(name)                                                                                                   \
    extern char vk_ps5_stub_##name[];                                                                                  \
    __attribute__((used)) static void *vk_ps5_ptr_##name = vk_ps5_stub_##name;                                       \
    __asm__(".pushsection .text.vk_ps5,\"ax\",@progbits\n"                                                            \
            ".globl " #name "\n.type " #name ",@function\n.p2align 4\n" #name ":\n"                                     \
            "\tjmp *vk_ps5_ptr_" #name "(%rip)\n.size " #name ", . - " #name "\n"                                     \
            ".p2align 4\nvk_ps5_stub_" #name ":\n"                                                                     \
            "\tleaq vk_ps5_name_" #name "(%rip), %rdi\n\tjmp vk_ps5_missing\n"                                        \
            ".popsection\n"                                                                                            \
            ".pushsection .rodata.vk_ps5,\"a\",@progbits\nvk_ps5_name_" #name ":\n\t.asciz \"" #name "\"\n"         \
            ".popsection\n");
#include "ps5_vk_list.h"
#undef VK_PS5

static const struct {
    const char *name;
    void **ptr;
} vk_ps5_table[] = {
#define VK_PS5(name) {#name, &vk_ps5_ptr_##name},
#include "ps5_vk_list.h"
#undef VK_PS5
};

static void vk_ps5_resolve(VkInstance instance) {
    for (size_t i = 0; i < sizeof vk_ps5_table / sizeof vk_ps5_table[0]; i++) {
        PFN_vkVoidFunction f = vk_icdGetInstanceProcAddr(instance, vk_ps5_table[i].name);
        if (f) __atomic_store_n(vk_ps5_table[i].ptr, (void *)f, __ATOMIC_RELEASE);
    }
}

// The four commands that exist before an instance: RADV answers them with a null instance.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name) {
    return vk_icdGetInstanceProcAddr(instance, name);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *count,
                                                                      VkExtensionProperties *props) {
    PFN_vkEnumerateInstanceExtensionProperties f =
        (PFN_vkEnumerateInstanceExtensionProperties)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    return f ? f(layer, count, props) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *props) {
    PFN_vkEnumerateInstanceLayerProperties f =
        (PFN_vkEnumerateInstanceLayerProperties)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceLayerProperties");
    if (f) return f(count, props);
    *count = 0;   // no loader, so no layers
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *alloc,
                                                VkInstance *instance) {
    PFN_vkCreateInstance f = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!f) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = f(info, alloc, instance);
    if (r == VK_SUCCESS) vk_ps5_resolve(*instance);
    return r;
}
