// checks textures by an index, stores without a format and 64-bit integers on the Pi's Vulkan driver
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define V(x) do { VkResult r_ = (x); if (r_) { printf("%s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)
static VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT; static VkDeviceMemory maps[8]; static int nmaps; // "cached" as 2nd argument: memory in the CPU's cache
static VkDevice d; static VkPhysicalDeviceMemoryProperties mp;
static VkDeviceMemory mem(VkMemoryRequirements r, VkMemoryPropertyFlags f, int addr) {
  uint32_t t = 0; while (!((r.memoryTypeBits >> t & 1) && (mp.memoryTypes[t].propertyFlags & f) == f)) t++;
  VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, 0, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
  VkMemoryAllocateInfo a = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, addr ? &af : 0, r.size, t}; VkDeviceMemory m; V(vkAllocateMemory(d, &a, 0, &m)); return m; }
static VkBuffer buf(size_t n, void **p, VkDeviceAddress *ad) {
  VkBufferCreateInfo b = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
  VkBuffer h; V(vkCreateBuffer(d, &b, 0, &h)); VkMemoryRequirements r; vkGetBufferMemoryRequirements(d, h, &r);
  VkDeviceMemory m = mem(r, want, 1); maps[nmaps++] = m; V(vkBindBufferMemory(d, h, m, 0)); V(vkMapMemory(d, m, 0, n, 0, p));
  VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, 0, h}; if (ad) *ad = vkGetBufferDeviceAddress(d, &ai); return h; }
static VkImage img(VkFormat f, uint32_t w, uint32_t h, uint32_t lv, VkImageUsageFlags u, VkImageView *v) {
  VkImageCreateInfo c = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, 0, 0, VK_IMAGE_TYPE_2D, f, {w, h, 1}, lv, 1, 1, VK_IMAGE_TILING_OPTIMAL, u};
  VkImage i; V(vkCreateImage(d, &c, 0, &i)); VkMemoryRequirements r; vkGetImageMemoryRequirements(d, i, &r); V(vkBindImageMemory(d, i, mem(r, 0, 0), 0));
  VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, i, VK_IMAGE_VIEW_TYPE_2D, f, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, lv, 0, 1}}; V(vkCreateImageView(d, &vi, 0, v)); return i; }
static VkDescriptorSetLayout lay(int n, const VkDescriptorType *t, const uint32_t *c) {
  VkDescriptorSetLayoutBinding b[4]; VkDescriptorBindingFlags f[4];
  for (int i = 0; i < n; i++) b[i] = (VkDescriptorSetLayoutBinding){i, t[i], c[i], VK_SHADER_STAGE_ALL, 0}, f[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, 0, n, f};
  VkDescriptorSetLayoutCreateInfo l = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi, VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, n, b}; VkDescriptorSetLayout h; V(vkCreateDescriptorSetLayout(d, &l, 0, &h)); return h; }
static void sync_all(int in) { for (int i = 0; i < nmaps; i++) { VkMappedMemoryRange r = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, 0, maps[i], 0, VK_WHOLE_SIZE}; V(in ? vkInvalidateMappedMemoryRanges(d, 1, &r) : vkFlushMappedMemoryRanges(d, 1, &r)); } }
int main(int argc, char **argv) {
  if (argc > 2) want |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  VkApplicationInfo ap = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2}; VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ap}; VkInstance in; V(vkCreateInstance(&ic, 0, &in));
  VkPhysicalDevice pd[4]; uint32_t n = 4; V(vkEnumeratePhysicalDevices(in, &n, pd)); VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd[0], &pp); printf("%s\n", pp.deviceName); vkGetPhysicalDeviceMemoryProperties(pd[0], &mp);
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; /* empty descriptors on, as metal2vulkan has it: the driver then asks for the size of every texture */ VkPhysicalDeviceRobustness2FeaturesEXT r2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT}; f12.pNext = &r2; VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12}; vkGetPhysicalDeviceFeatures2(pd[0], &f2);
  float pr = 1; VkDeviceQueueCreateInfo qc = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &pr}; VkDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qc}; const char *ext[] = {VK_EXT_ROBUSTNESS_2_EXTENSION_NAME}; dc.enabledExtensionCount = 1; dc.ppEnabledExtensionNames = ext; printf("empty descriptors %d\n", r2.nullDescriptor); V(vkCreateDevice(pd[0], &dc, 0, &d)); VkQueue q; vkGetDeviceQueue(d, 0, 0, &q);
  VkCommandPoolCreateInfo cp = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; VkCommandPool pool; V(vkCreateCommandPool(d, &cp, 0, &pool)); VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, 0, 1}; VkCommandBuffer c; V(vkAllocateCommandBuffers(d, &ca, &c));
  enum { NT = 300, NI = 9, N = 256, BIG = 65536 };
  uint32_t *up, *out, *back; VkDeviceAddress oa; VkBuffer bu = buf(NT * 1024 + 4096, (void **)&up, 0), bo = buf(N * 48, (void **)&out, &oa), bb = buf(65536, (void **)&back, 0); memset(back, 0, 65536);
  VkDescriptorSetLayout L[3] = {lay(1, (VkDescriptorType[]){VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE}, (uint32_t[]){BIG}), lay(1, (VkDescriptorType[]){VK_DESCRIPTOR_TYPE_SAMPLER}, (uint32_t[]){4000}), lay(2, (VkDescriptorType[]){VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, (uint32_t[]){BIG, BIG})};
  VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, BIG}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4000}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * BIG}}; VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 3, 3, ps}; VkDescriptorPool dp; V(vkCreateDescriptorPool(d, &pi, 0, &dp));
  VkDescriptorSetAllocateInfo da = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, dp, 3, L}; VkDescriptorSet S[3]; V(vkAllocateDescriptorSets(d, &da, S));
  VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16}; VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 3, L, 1, &pc}; VkPipelineLayout PL; V(vkCreatePipelineLayout(d, &pl, 0, &PL));
  FILE *fp = fopen(argv[1], "rb"); static uint32_t code[65536]; size_t cn = fread(code, 1, sizeof code, fp); VkShaderModuleCreateInfo sm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, cn, code}; VkShaderModule M; V(vkCreateShaderModule(d, &sm, 0, &M));
  VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, 0, 0, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_COMPUTE_BIT, M, "main"}, PL}; VkPipeline P; V(vkCreateComputePipelines(d, 0, 1, &cpi, 0, &P)); puts("pipeline made");
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; V(vkBeginCommandBuffer(c, &bi));
  VkImageMemoryBarrier all = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, P); 
  static VkImageView tv[NT], iv[NI + 1]; VkImage I[NI + 1];
  for (uint32_t i = 0; i < NT; i++) { uint32_t w = 4 + i % 13, h = 4 + i % 7; VkImage t = img(VK_FORMAT_R8G8B8A8_UNORM, w, h, 1 + i % 3, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &tv[i]);
    all.image = t; vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &all);
    VkClearColorValue cv = {{(i & 255) / 255.f, (i >> 8) / 255.f, (255 - (i & 255)) / 255.f, 1}}; VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1}; vkCmdClearColorImage(c, t, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &sr); }
  const VkFormat F[NI + 1] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R32G32B32A32_UINT};
  const int W[NI + 1] = {4, 8, 16, 4, 4, 4, 4, 1, 4, 16};
  for (int i = 0; i <= NI; i++) { I[i] = img(F[i], 64, 4, 1, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &iv[i]); all.image = I[i]; vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &all); }
  VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT}; vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, 0, 0, 0);
  vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, PL, 0, 3, S, 0, 0); struct { uint64_t a; uint32_t t, i; } k = {oa, NT, NI}; vkCmdPushConstants(c, PL, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &k); vkCmdDispatch(c, N / 64, 1, 1);
  vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, 0, 0, 0);
  for (int i = 0; i <= NI; i++) { VkBufferImageCopy r = {i * 2048, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0}, {64, 1, 1}}; vkCmdCopyImageToBuffer(c, I[i], VK_IMAGE_LAYOUT_GENERAL, bb, 1, &r); }
  V(vkEndCommandBuffer(c));
  // the descriptors are written after they were bound: update after bind
  VkSampler sa[2]; for (int i = 0; i < 2; i++) { VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, 0, 0, i, i, 0, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE}; V(vkCreateSampler(d, &si, 0, &sa[i])); VkDescriptorImageInfo ii = {sa[i]}; VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, S[1], 0, i, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &ii}; vkUpdateDescriptorSets(d, 1, &w, 0, 0); }
  for (int i = 0; i < NT; i++) { VkDescriptorImageInfo ii = {0, tv[i], VK_IMAGE_LAYOUT_GENERAL}; VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, S[0], 0, i, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii}; vkUpdateDescriptorSets(d, 1, &w, 0, 0); }
  for (int i = 0; i <= NI; i++) { VkDescriptorImageInfo ii = {0, iv[i], VK_IMAGE_LAYOUT_GENERAL}; VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, S[2], i == NI, i == NI ? 0 : i, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii}; vkUpdateDescriptorSets(d, 1, &w, 0, 0); }
  sync_all(0); VkFenceCreateInfo fc = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fe; V(vkCreateFence(d, &fc, 0, &fe)); VkSubmitInfo su = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c}; V(vkQueueSubmit(q, 1, &su, fe)); V(vkWaitForFences(d, 1, &fe, 1, 5000000000ull));
  sync_all(1);
  int bt = 0, bs = 0, b64 = 0;
  for (uint32_t i = 0; i < N; i++) { uint32_t *o = out + i * 12, t = (i * 7 + 3) % NT; uint32_t w = 4 + t % 13, h = 4 + t % 7;
    if (o[0] != (t & 255) || o[1] != t >> 8 || o[2] != 255 - (t & 255) || o[3] != 255 || o[4] != (t & 255)) { if (!bt++) printf("texture %u lane %u: %u %u %u %u fetch %u\n", t, i, o[0], o[1], o[2], o[3], o[4]); }
    if (o[5] != w || o[6] != h || o[7] != 1 + t % 3) { if (!bs++) printf("size %u: %u %u levels %u, want %u %u %u\n", t, o[5], o[6], o[7], w, h, 1 + t % 3); }
    uint64_t x = (uint64_t)i * 0x123456789abcdefULL + 0xfffffffffULL; x = (x >> 7) ^ (x * 1000003ULL) ^ (x / 12345ULL); if ((i & 3) == 2) x -= 5; if (o[8] != (uint32_t)x || o[9] != x >> 32 || o[10] != t || o[11] != 0x55) { if (!b64++) printf("int64 %u: %08x%08x want %016llx\n", i, o[9], o[8], (unsigned long long)x); } }
  printf("of %d: wrong textures %d, wrong sizes %d, wrong 64-bit results %d\n", N, bt, bs, b64);
  for (int i = 0; i <= NI; i++) { printf("format %d:", F[i]); uint8_t *b = (uint8_t *)back + i * 2048; for (int x = 0; x < 2; x++) { printf(" "); for (int j = 0; j < W[i]; j++) printf("%02x", b[x * W[i] + j]); } puts(""); }
  return bt || bs || b64; }
