/*
 * vgpuvram - print the host GPU's local memory in MiB: the largest DEVICE_LOCAL heap of the Venus
 * Vulkan device.  install.ps1 stores it as the adapter's VideoMemoryMB, which the kernel driver
 * reports as dedicated video memory.  Prints nothing and exits 1 when no Venus device is found.
 * A second line names the host GPU vendor and whether the hypervisor honors the guest PAT
 * ("host vendor=0x8086 pat=ignored"): Intel hosts export GPU memory uncached, and without a
 * PAT-honoring hypervisor the guest cannot read it coherently (install.ps1 warns about it).
 * Build: build/build_tests.sh (shipped in the package's tools/).
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <windows.h>

/* A really write-combined page is read uncached, dozens of times slower than a write-back one. */
static int
pat_honored(void)
{
    const SIZE_T size = 256 * 1024, count = size / sizeof(unsigned long long);
    volatile unsigned long long *wb = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    volatile unsigned long long *wc =
        VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!wb || !wc)
        return 1;
    LARGE_INTEGER t[3];
    unsigned long long sum = 0;
    for (SIZE_T i = 0; i < count; i++) {
        wb[i] = i;
        wc[i] = i;
    }
    for (SIZE_T i = 0; i < count; i++)
        sum += wb[i];
    QueryPerformanceCounter(&t[0]);
    for (int r = 0; r < 4; r++)
        for (SIZE_T i = 0; i < count; i++)
            sum += wb[i];
    QueryPerformanceCounter(&t[1]);
    for (int r = 0; r < 4; r++)
        for (SIZE_T i = 0; i < count; i++)
            sum += wc[i];
    QueryPerformanceCounter(&t[2]);
    const LONGLONG a = t[1].QuadPart - t[0].QuadPart, b = t[2].QuadPart - t[1].QuadPart;
    (void)sum;
    return b > 8 * (a > 0 ? a : 1);
}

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
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pds[i], &props);
        if (!strstr(props.deviceName, "Venus"))
            continue;
        vendor = props.vendorID;
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(pds[i], &mp);
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
            if ((mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[h].size > best)
                best = mp.memoryHeaps[h].size;
    }
    vkDestroyInstance(inst, NULL);
    if (!best)
        return 1;
    printf("%llu\n", best >> 20);
    printf("host vendor=0x%04x pat=%s\n", vendor, pat_honored() ? "honored" : "ignored");
    return 0;
}
