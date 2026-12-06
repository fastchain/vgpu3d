/*
 * vkmapleak - Vulkan mapped-memory leak check: allocates, maps, writes and frees host-visible memory
 * in a loop and compares the process's reserved-only address space and handle count before and after.
 * A driver that leaves the mapping window of a freed allocation reserved grows by the allocation size
 * per round (32-bit apps then run out of address space).  usage: vkmapleak [rounds] [MiB per allocation]
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <vulkan/vulkan.h>

/* Address space reserved but not committed, in MiB. */
static double
reserved_mib(void)
{
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T total = 0;
    for (const char *p = NULL; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);
         p = (const char *)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State == MEM_RESERVE)
            total += mbi.RegionSize;
        if ((const char *)mbi.BaseAddress + mbi.RegionSize <= p)
            break;
    }
    return total / 1048576.0;
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const unsigned rounds = argc > 1 ? (unsigned)atoi(argv[1]) : 400;
    const VkDeviceSize size = (VkDeviceSize)(argc > 2 ? atoi(argv[2]) : 4) << 20;

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkmapleak", 1, NULL, 0, VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app };
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
        printf("[FAIL] vkCreateInstance\n");
        return 1;
    }
    uint32_t n = 1;
    VkPhysicalDevice pd;
    VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) {
        printf("[FAIL] vkEnumeratePhysicalDevices\n");
        return 1;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("[INFO] device: %s\n", props.deviceName);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci };
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) {
        printf("[FAIL] vkCreateDevice\n");
        return 1;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
            type = i;
    if (type == UINT32_MAX) {
        printf("[FAIL] no host-visible memory type\n");
        return 1;
    }

    double reserved0 = 0;
    DWORD handles0 = 0, handles1 = 0;
    unsigned bad = 0;
    for (unsigned i = 0; i < rounds + 8; i++) {
        if (i == 8) { /* after a warm-up: caches and pools are populated */
            reserved0 = reserved_mib();
            GetProcessHandleCount(GetCurrentProcess(), &handles0);
        }
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, size, type };
        VkDeviceMemory mem;
        void *p = NULL;
        if (vkAllocateMemory(dev, &ai, NULL, &mem) != VK_SUCCESS) {
            printf("[FAIL] vkAllocateMemory in round %u\n", i);
            return 1;
        }
        if (vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) {
            printf("[FAIL] vkMapMemory in round %u\n", i);
            return 1;
        }
        memset(p, (int)i, (size_t)size);
        bad += ((unsigned char *)p)[size - 1] != (unsigned char)i;
        vkUnmapMemory(dev, mem);
        vkFreeMemory(dev, mem, NULL);
    }
    Sleep(500); /* deferred destroys */
    const double grown = reserved_mib() - reserved0;
    GetProcessHandleCount(GetCurrentProcess(), &handles1);
    const double total = rounds * (double)(size >> 20);
    printf("[%s] %u rounds of %u MiB written and read back\n", bad ? "FAIL" : "PASS", rounds, (unsigned)(size >> 20));
    const int leak = grown > total / 10 && grown > 64;
    printf("[%s] reserved address space grew %.1f MiB over %.0f MiB of allocations\n", leak ? "FAIL" : "PASS", grown,
           total);
    const int hleak = handles1 > handles0 + rounds / 10;
    printf("[%s] handles %lu -> %lu\n", hleak ? "FAIL" : "PASS", handles0, handles1);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    const int ok = !bad && !leak && !hleak;
    printf("RESULT: %s\n", ok ? "all checks passed" : "FAIL");
    return ok ? 0 : 1;
}
