// vkcopy: a vulkan program that only moves memory, for the gb205 model (it has
// no shader cores): host buffer -> device memory -> host buffer, then a fill.
//   vkcopy [vendor hex] [loops]      exit 0 only when every word is right.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CK(x) do { VkResult r_ = (x); if (r_) { printf("vkcopy: FAIL %s = %d\n", #x, r_); return 1; } } while (0)
#define N (256 * 1024)          // words

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static int buf(VkMemoryPropertyFlags want, VkBuffer *b, VkDeviceMemory *m)
{
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = N * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    CK(vkCreateBuffer(dev, &bi, NULL, b));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, *b, &r);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (!(r.memoryTypeBits & (1u << i)) || (mp.memoryTypes[i].propertyFlags & want) != want) continue;
        VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = i };
        CK(vkAllocateMemory(dev, &ai, NULL, m));
        CK(vkBindBufferMemory(dev, *b, *m, 0));
        return 0;
    }
    printf("vkcopy: FAIL no memory type\n");
    return 1;
}

static VkBool32 VKAPI_CALL tell(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT t,
                                const VkDebugUtilsMessengerCallbackDataEXT *d, void *u)
{
    (void)sev; (void)t; (void)u;
    if (!strstr(d->pMessage, "ignored because not selected")) printf("vkcopy: driver says: %.300s\n", d->pMessage);
    return VK_FALSE;
}

int main(int argc, char **argv)
{
    uint32_t want = argc > 1 ? strtoul(argv[1], NULL, 16) : 0x10de, loops = argc > 2 ? atoi(argv[2]) : 1;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    const char *ext[] = { VK_EXT_DEBUG_UTILS_EXTENSION_NAME };
    VkDebugUtilsMessengerCreateInfoEXT mi = { .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, .messageSeverity = 0x1100,
        .messageType = 7, .pfnUserCallback = tell };
    ii.pNext = &mi;
    ii.enabledExtensionCount = 1;
    ii.ppEnabledExtensionNames = ext;
    VkInstance in;
    CK(vkCreateInstance(&ii, NULL, &in));
    PFN_vkCreateDebugUtilsMessengerEXT mk = (void *)vkGetInstanceProcAddr(in, "vkCreateDebugUtilsMessengerEXT");
    VkDebugUtilsMessengerEXT ms;
    if (mk) mk(in, &mi, NULL, &ms);
    VkPhysicalDevice pd[8], pick = NULL;
    uint32_t n = 8;
    CK(vkEnumeratePhysicalDevices(in, &n, pd));
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        printf("vkcopy: device %x:%x %s\n", p.vendorID, p.deviceID, p.deviceName);
        if (p.vendorID == want && !pick) pick = pd[i];
    }
    if (!pick) { printf("vkcopy: FAIL no device of vendor %x\n", want); return 1; }
    vkGetPhysicalDeviceMemoryProperties(pick, &mp);
    float pr = 1;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr };
    VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
    CK(vkCreateDevice(pick, &di, NULL, &dev));
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkBuffer up, vr, dn;
    VkDeviceMemory mu, mv, md;
    uint32_t *pu, *pn;
    if (buf(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &up, &mu) ||
        buf(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &vr, &mv) ||
        buf(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &dn, &md)) return 1;
    CK(vkMapMemory(dev, mu, 0, VK_WHOLE_SIZE, 0, (void **)&pu));
    CK(vkMapMemory(dev, md, 0, VK_WHOLE_SIZE, 0, (void **)&pn));
    VkCommandPoolCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandPool cp;
    CK(vkCreateCommandPool(dev, &ci, NULL, &cp));
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence f;
    CK(vkCreateFence(dev, &fi, NULL, &f));
    for (uint32_t l = 0; l < loops; l++) {
        for (uint32_t i = 0; i < N; i++) { pu[i] = i * 2654435761u ^ l; pn[i] = 0; }
        VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .commandBufferCount = 1 };
        VkCommandBuffer c;
        CK(vkAllocateCommandBuffers(dev, &ca, &c));
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CK(vkBeginCommandBuffer(c, &bi));
        VkBufferCopy r = { 0, 0, N * 4 };
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        vkCmdCopyBuffer(c, up, vr, 1, &r);
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        vkCmdFillBuffer(c, vr, N * 2, N * 2, 0xabcd1234u + l);
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        vkCmdCopyBuffer(c, vr, dn, 1, &r);
        CK(vkEndCommandBuffer(c));
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c };
        CK(vkQueueSubmit(q, 1, &si, f));
        CK(vkWaitForFences(dev, 1, &f, VK_TRUE, 20000000000ull));
        CK(vkResetFences(dev, 1, &f));
        uint32_t bad = 0, first = 0;
        for (uint32_t i = 0; i < N; i++) {
            uint32_t w = i < N / 2 ? (i * 2654435761u ^ l) : 0xabcd1234u + l;
            if (pn[i] != w && !bad++) first = i;
        }
        if (bad) { printf("vkcopy: FAIL loop %u: %u words wrong, first %u = %08x\n", l, bad, first, pn[first]); return 1; }
        vkFreeCommandBuffers(dev, cp, 1, &c);
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(in, NULL);
    printf("vkcopy: PASS %u loops of 1 MiB\n", loops);
    return 0;
}
