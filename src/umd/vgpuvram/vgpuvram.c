/*
 * vgpuvram - print the host GPU's local memory in MiB: the largest DEVICE_LOCAL heap of the Venus
 * Vulkan device.  install.ps1 stores it as the adapter's VideoMemoryMB, which the kernel driver
 * reports as dedicated video memory.  Prints nothing and exits 1 when no Venus device is found.
 * A second line names the host GPU vendor and how the Vulkan driver ended up mapping host GPU memory
 * ("host vendor=0x8086 memory=coherent|write-combined|stale"): on some Intel hosts the GPU writes it
 * without CPU-cache coherency; the driver then maps it write-combined, and when the hypervisor ignores
 * the guest PAT as well nothing is left ("stale", install.ps1 warns about it).
 * Build: build/build_tests.sh (shipped in the package's tools/).
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <windows.h>

int
main(void)
{
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vgpuvram", 1, NULL, 0, VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai };
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS)
        return 1;
    VkPhysicalDevice pds[8];
    uint32_t n = 8;
    vkEnumeratePhysicalDevices(inst, &n, pds);
    unsigned long long best = 0;
    unsigned vendor = 0;
    VkPhysicalDevice venus = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pds[i], &props);
        if (!strstr(props.deviceName, "Venus"))
            continue;
        vendor = props.vendorID;
        venus = pds[i];
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(pds[i], &mp);
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
            if ((mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[h].size > best)
                best = mp.memoryHeaps[h].size;
    }
    /* the driver measures the host memory when the first device is created and leaves the result in
     * this process' environment */
    char memory[32] = "coherent";
    if (venus) {
        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
        VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qi };
        VkDevice dev;
        if (vkCreateDevice(venus, &di, NULL, &dev) == VK_SUCCESS) {
            GetEnvironmentVariableA("VGPU_HOST_MEMORY", memory, sizeof(memory));
            vkDestroyDevice(dev, NULL);
        } else {
            strcpy(memory, "unknown");
        }
    }
    vkDestroyInstance(inst, NULL);
    if (!best)
        return 1;
    printf("%llu\n", best >> 20);
    printf("host vendor=0x%04x memory=%s\n", vendor, memory);
    return 0;
}
