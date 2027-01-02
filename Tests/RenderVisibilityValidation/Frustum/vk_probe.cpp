#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    using u32 = std::uint32_t;
    using Float4 = std::array<float, 4>;
    using PlaneSet = std::array<Float4, 6>;
    static_assert(std::endian::native == std::endian::little);
    static_assert(sizeof(float) == 4);

    constexpr u32 MaxBatches = 512;
    constexpr u32 MaxCases = 4096;
    constexpr u32 ForceVisible = 1;
    constexpr std::array<u32, 11> Bindings{0, 1, 2, 3, 6, 7, 8, 9, 10, 11, 12};

    struct Case
    {
        Float4 minimum;
        Float4 maximum;
        Float4 sphere;
        u32 forceVisible;
    };
    static_assert(sizeof(Case) == 52);

    struct Batch
    {
        PlaneSet planes;
        u32 flags;
        Float4 cameraDistance;
        std::vector<Case> cases;
    };

    // Matches CullingConstants in both shader entry points.
    struct Constants
    {
        std::array<Float4, 4> viewProjection{};
        PlaneSet planes;
        Float4 camera;
        Float4 params;
        std::array<u32, 4> counts;
        std::array<u32, 4> tableCounts0;
        std::array<u32, 4> tableCounts1;
    };
    static_assert(offsetof(Constants, counts) == 192 && sizeof(Constants) == 240);

    void Check(VkResult result, const char* operation)
    {
        if (result != VK_SUCCESS)
            throw std::runtime_error(std::string(operation) + " failed (" + std::to_string(result) + ")");
    }

    template <typename T>
    void Read(std::istream& input, T& value)
    {
        if (!input.read(reinterpret_cast<char*>(&value), sizeof(value)))
            throw std::runtime_error("Truncated input");
    }

    std::vector<Batch> ReadCases(const char* path)
    {
        std::ifstream input(path, std::ios::binary);
        u32 count{};
        Read(input, count);
        if (count == 0 || count > MaxBatches)
            throw std::runtime_error("Batch count outside [1,512]");
        std::vector<Batch> batches(count);
        for (Batch& batch : batches)
        {
            Read(input, batch.planes);
            Read(input, batch.flags);
            Read(input, batch.cameraDistance);
            Read(input, count);
            if ((batch.flags & ~3u) || count == 0 || count > MaxCases)
                throw std::runtime_error("Invalid flags or case count outside [1,4096]");
            batch.cases.resize(count);
            for (Case& inputCase : batch.cases)
            {
                Read(input, inputCase);
                if (inputCase.forceVisible > 1)
                    throw std::runtime_error("Invalid forceVisible value");
            }
        }
        if (input.peek() != std::char_traits<char>::eof())
            throw std::runtime_error("Unexpected bytes after input batches");
        return batches;
    }

    std::vector<u32> ReadSpirv(const char* path)
    {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto length = static_cast<std::streamoff>(input.tellg());
        if (length < 20 || length > 16 * 1024 * 1024 || length % 4)
            throw std::runtime_error(std::string("Invalid SPIR-V file: ") + path);
        std::vector<u32> words(static_cast<std::size_t>(length) / 4);
        input.seekg(0);
        if (!input.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(length)) ||
            words[0] != 0x07230203)
            throw std::runtime_error(std::string("Invalid SPIR-V magic or read: ") + path);
        return words;
    }

    struct Buffer
    {
        VkBuffer handle{};
        VkDeviceMemory memory{};
        std::byte* host{};
        VkDeviceSize size{};

        std::byte* Row(std::size_t index, std::size_t stride) const
        {
            return host + index * stride;
        }
    };

    // Indices are dwords relative to one shader row.
    void Put(std::byte* row, std::size_t word, u32 value)
    {
        std::memcpy(row + word * 4, &value, sizeof(value));
    }

    void Put(std::byte* row, std::size_t word, const Float4& value)
    {
        std::memcpy(row + word * 4, value.data(), sizeof(value));
    }

    void Ref(std::byte* row, std::size_t word, u32 slot)
    {
        Put(row, word, slot);
        Put(row, word + 1, 1);
    }

    void LiveHeader(std::byte* row, u32 object)
    {
        Put(row, 0, object); // objectId.x
        Put(row, 2, 1);      // schemaVersion
        Put(row, 3, 1);      // generation
        Put(row, 4, 1);      // live flag
    }

    struct Probe
    {
        VkInstance instance{};
        VkDevice device{};
        VkQueue queue{};
        VkFence fence{};
        VkCommandPool commandPool{};
        VkCommandBuffer command{};
        VkDescriptorSetLayout setLayout{};
        VkDescriptorPool descriptorPool{};
        VkDescriptorSet descriptors{};
        VkPipelineLayout pipelineLayout{};
        VkPipeline legacy{};
        VkPipeline resident{};
        VkPhysicalDeviceMemoryProperties memoryProperties{};
        std::array<Buffer, 13> buffers{};

        Probe() = default;
        Probe(const Probe&) = delete;
        Probe& operator=(const Probe&) = delete;

        ~Probe()
        {
            if (device)
            {
                vkDestroyPipeline(device, resident, nullptr);
                vkDestroyPipeline(device, legacy, nullptr);
                vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
                vkDestroyDescriptorPool(device, descriptorPool, nullptr);
                vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
                vkDestroyFence(device, fence, nullptr);
                vkDestroyCommandPool(device, commandPool, nullptr);
                for (const Buffer& buffer : buffers)
                {
                    if (buffer.host)
                        vkUnmapMemory(device, buffer.memory);
                    vkDestroyBuffer(device, buffer.handle, nullptr);
                    vkFreeMemory(device, buffer.memory, nullptr);
                }
                vkDestroyDevice(device, nullptr);
            }
            if (instance)
                vkDestroyInstance(instance, nullptr);
        }

        void Initialize(u32 capacity)
        {
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "RenderVerseX culling probe";
            app.apiVersion = VK_API_VERSION_1_2;
            VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            instanceInfo.pApplicationInfo = &app;
            Check(vkCreateInstance(&instanceInfo, nullptr, &instance), "vkCreateInstance");
            u32 count{};
            Check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "vkEnumeratePhysicalDevices");
            std::vector<VkPhysicalDevice> devices(count);
            Check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "vkEnumeratePhysicalDevices");

            VkPhysicalDevice physical{};
            VkPhysicalDeviceProperties selected{};
            u32 family{};
            int best = -1;
            for (VkPhysicalDevice candidate : devices)
            {
                VkPhysicalDeviceProperties properties{};
                vkGetPhysicalDeviceProperties(candidate, &properties);
                if (properties.apiVersion < VK_API_VERSION_1_2 ||
                    properties.limits.maxPerStageDescriptorStorageBuffers < 10)
                    continue;
                const int preference =
                    properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 :
                    properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
                if (preference <= best)
                    continue;
                u32 queueCount{};
                vkGetPhysicalDeviceQueueFamilyProperties(candidate, &queueCount, nullptr);
                std::vector<VkQueueFamilyProperties> families(queueCount);
                vkGetPhysicalDeviceQueueFamilyProperties(candidate, &queueCount, families.data());
                for (u32 i = 0; i < queueCount; ++i)
                {
                    if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
                    {
                        physical = candidate;
                        selected = properties;
                        family = i;
                        best = preference;
                        break;
                    }
                }
            }
            if (!physical)
                throw std::runtime_error("No Vulkan 1.2 compute device has the required descriptor limit");
            std::cout << "device=" << selected.deviceName
                      << " type=" << selected.deviceType << " vendor=" << selected.vendorID
                      << " deviceId=" << selected.deviceID << " driver=" << selected.driverVersion
                      << " api=" << selected.apiVersion << std::endl;
            vkGetPhysicalDeviceMemoryProperties(physical, &memoryProperties);
            const float priority = 1.0f;
            VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queueInfo.queueFamilyIndex = family;
            queueInfo.queueCount = 1;
            queueInfo.pQueuePriorities = &priority;
            VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            deviceInfo.queueCreateInfoCount = 1;
            deviceInfo.pQueueCreateInfos = &queueInfo;
            Check(vkCreateDevice(physical, &deviceInfo, nullptr, &device), "vkCreateDevice");
            vkGetDeviceQueue(device, family, 0, &queue);
            VkCommandPoolCreateInfo commandPoolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            commandPoolInfo.queueFamilyIndex = family;
            Check(vkCreateCommandPool(device, &commandPoolInfo, nullptr, &commandPool), "vkCreateCommandPool");
            VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            commandInfo.commandPool = commandPool;
            commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            commandInfo.commandBufferCount = 1;
            Check(vkAllocateCommandBuffers(device, &commandInfo, &command), "vkAllocateCommandBuffers");
            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            Check(vkCreateFence(device, &fenceInfo, nullptr, &fence), "vkCreateFence");

            MakeBuffer(0, sizeof(Constants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            MakeBuffer(1, capacity * 224, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            MakeBuffer(2, capacity * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            MakeBuffer(3, capacity * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            MakeBuffer(6, 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            const std::array<u32, 6> strides{80, 96, 192, 96, 80, 112};
            for (u32 i = 0; i < strides.size(); ++i)
                MakeBuffer(7 + i, (capacity + 1) * strides[i], VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            MakeDescriptors();
        }

        void MakeBuffer(u32 binding, VkDeviceSize size, VkBufferUsageFlags usage)
        {
            Buffer& buffer = buffers[binding];
            buffer.size = size;
            VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            info.size = size;
            info.usage = usage;
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            Check(vkCreateBuffer(device, &info, nullptr, &buffer.handle), "vkCreateBuffer");
            VkMemoryRequirements requirements{};
            vkGetBufferMemoryRequirements(device, buffer.handle, &requirements);
            constexpr auto hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            u32 memoryType = 0;
            for (; memoryType < memoryProperties.memoryTypeCount; ++memoryType)
                if ((requirements.memoryTypeBits & (1u << memoryType)) &&
                    (memoryProperties.memoryTypes[memoryType].propertyFlags & hostFlags) == hostFlags)
                    break;
            if (memoryType == memoryProperties.memoryTypeCount)
                throw std::runtime_error("No host-visible coherent memory for probe buffer");
            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            alloc.allocationSize = requirements.size;
            alloc.memoryTypeIndex = memoryType;
            Check(vkAllocateMemory(device, &alloc, nullptr, &buffer.memory), "vkAllocateMemory");
            Check(vkBindBufferMemory(device, buffer.handle, buffer.memory, 0), "vkBindBufferMemory");
            void* host{};
            Check(vkMapMemory(device, buffer.memory, 0, size, 0, &host), "vkMapMemory");
            buffer.host = static_cast<std::byte*>(host);
        }

        void MakeDescriptors()
        {
            std::array<VkDescriptorSetLayoutBinding, Bindings.size()> layoutBindings{};
            for (std::size_t i = 0; i < Bindings.size(); ++i)
                layoutBindings[i] = {Bindings[i], i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER :
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
            VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            setInfo.bindingCount = static_cast<u32>(layoutBindings.size());
            setInfo.pBindings = layoutBindings.data();
            Check(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout), "vkCreateDescriptorSetLayout");

            const std::array<VkDescriptorPoolSize, 2> poolSizes{{
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 10}}};
            VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = static_cast<u32>(poolSizes.size());
            poolInfo.pPoolSizes = poolSizes.data();
            Check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool), "vkCreateDescriptorPool");

            VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            alloc.descriptorPool = descriptorPool;
            alloc.descriptorSetCount = 1;
            alloc.pSetLayouts = &setLayout;
            Check(vkAllocateDescriptorSets(device, &alloc, &descriptors), "vkAllocateDescriptorSets");
            std::array<VkDescriptorBufferInfo, Bindings.size()> infos{};
            std::array<VkWriteDescriptorSet, Bindings.size()> writes{};
            for (std::size_t i = 0; i < Bindings.size(); ++i)
            {
                const u32 binding = Bindings[i];
                const Buffer& buffer = buffers[binding];
                infos[i] = {buffer.handle, 0, buffer.size};
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptors, binding,
                             0, 1, layoutBindings[i].descriptorType, nullptr, &infos[i], nullptr};
            }
            vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
            VkPipelineLayoutCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pipelineInfo.setLayoutCount = 1;
            pipelineInfo.pSetLayouts = &setLayout;
            Check(vkCreatePipelineLayout(device, &pipelineInfo, nullptr, &pipelineLayout), "vkCreatePipelineLayout");
        }

        void MakePipeline(const std::vector<u32>& words, const char* entry, VkPipeline& pipeline) const
        {
            VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            shaderInfo.codeSize = words.size() * sizeof(u32);
            shaderInfo.pCode = words.data();
            VkShaderModule shader{};
            Check(vkCreateShaderModule(device, &shaderInfo, nullptr, &shader), "vkCreateShaderModule");
            VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            info.layout = pipelineLayout;
            info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                          VK_SHADER_STAGE_COMPUTE_BIT, shader, entry, nullptr};
            const VkResult result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
            vkDestroyShaderModule(device, shader, nullptr);
            Check(result, "vkCreateComputePipelines");
        }

        void Populate(const Batch& batch, bool useResident)
        {
            for (u32 binding : Bindings)
                std::memset(buffers[binding].host, 0, static_cast<std::size_t>(buffers[binding].size));
            const u32 count = static_cast<u32>(batch.cases.size());
            const u32 slots = count + 1;
            Constants constants{};
            constants.planes = batch.planes;
            constants.camera = batch.cameraDistance;
            constants.params = {batch.cameraDistance[3], 0.0f,
                                static_cast<float>(batch.flags & 1u),
                                static_cast<float>((batch.flags >> 1u) & 1u)};
            constants.counts = {count, 1, 1, 0};
            constants.tableCounts0 = {slots, slots, slots, slots};
            constants.tableCounts1 = {slots, slots, 0, 0};
            std::memcpy(buffers[0].host, &constants, sizeof(constants));
            std::memset(buffers[3].host, 0xff, count * sizeof(u32));

            for (u32 i = 0; i < count; ++i)
            {
                const Case& input = batch.cases[i];
                Put(buffers[2].Row(i, 16), 0, i);
                Put(buffers[2].Row(i, 16), 2, i);
                if (!useResident)
                {
                    std::byte* row = buffers[1].Row(i, 224);
                    Put(row, 32, input.sphere);
                    Put(row, 36, input.minimum);
                    Put(row, 40, input.maximum);
                    Put(row, 46, 3); // indexCount
                    Put(row, 53, input.forceVisible);
                    continue;
                }

                // Persistent table slot zero is invalid. The dispatch index
                // and resident candidate index still start at zero.
                const u32 slot = i + 1;
                std::byte* candidate = buffers[1].Row(i, 48);
                Ref(candidate, 0, slot); // primitive
                Ref(candidate, 2, slot); // draw
                Put(candidate, 4, slot); // objectIdLow
                Put(candidate, 6, 1); // requiredPassMask
                Put(candidate, 8, i); // drawGroupVisibleOffset
                Put(candidate, 9, i); // rasterInstanceIndex

                std::byte* primitive = buffers[7].Row(slot, 80);
                LiveHeader(primitive, slot);
                Ref(primitive, 8, slot); // bounds
                Ref(primitive, 10, slot); // transform
                Ref(primitive, 12, slot); // firstDraw
                Put(primitive, 14, 1); // drawCount

                std::byte* bounds = buffers[8].Row(slot, 96);
                LiveHeader(bounds, slot);
                Put(bounds, 8, input.minimum);
                Put(bounds, 12, input.maximum);
                Put(bounds, 16, input.sphere);
                Put(bounds, 20, input.forceVisible ? ForceVisible : 0);

                LiveHeader(buffers[9].Row(slot, 192), slot); // transform
                LiveHeader(buffers[10].Row(slot, 96), slot); // material
                std::byte* geometry = buffers[11].Row(slot, 80);
                LiveHeader(geometry, slot);
                Put(geometry, 15, 3); // indexCount

                std::byte* draw = buffers[12].Row(slot, 112);
                LiveHeader(draw, slot);
                Ref(draw, 8, slot); // primitive
                Ref(draw, 10, slot); // material
                Ref(draw, 12, slot); // geometry
                Put(draw, 14, 3); // indexCount
                Put(draw, 15, 1); // instanceCount
                Put(draw, 19, 1); // passMask
            }
        }

        void Dispatch(const Batch& batch, bool useResident, std::ofstream& output)
        {
            Populate(batch, useResident);
            Check(vkResetFences(device, 1, &fence), "vkResetFences");
            Check(vkResetCommandBuffer(command, 0), "vkResetCommandBuffer");
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            Check(vkBeginCommandBuffer(command, &begin), "vkBeginCommandBuffer");
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, useResident ? resident : legacy);
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout,
                                    0, 1, &descriptors, 0, nullptr);
            const u32 count = static_cast<u32>(batch.cases.size());
            vkCmdDispatch(command, (count + 63) / 64, 1, 1);
            VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 1, &barrier, 0, nullptr, 0, nullptr);
            Check(vkEndCommandBuffer(command), "vkEndCommandBuffer");
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &command;
            Check(vkQueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit");
            const VkResult result = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ULL);
            if (result == VK_TIMEOUT)
            {
                // Stop without destroying resources the timed-out queue may still access.
                std::cerr << "Compute dispatch timed out after 10 seconds" << std::endl;
                std::_Exit(3);
            }
            Check(result, "vkWaitForFences");
            for (u32 i = 0; i < count; ++i)
            {
                u32 bit{};
                std::memcpy(&bit, buffers[3].Row(i, 4), sizeof(bit));
                if (bit > 1)
                    throw std::runtime_error("Shader did not write a binary visibility result");
                output.write(reinterpret_cast<const char*>(&bit), sizeof(bit));
            }
            if (!output)
                throw std::runtime_error("Visibility output write failed");
        }
    };
}

int main(int argc, char** argv)
{
    if (argc != 5)
    {
        std::cerr << "usage: vk_probe <legacy.spv> <resident.spv> <cases.bin> <masks.bin>\n";
        return 2;
    }
    try
    {
        const auto legacyWords = ReadSpirv(argv[1]);
        const auto residentWords = ReadSpirv(argv[2]);
        const auto batches = ReadCases(argv[3]);
        u32 maxCases = 0;
        for (const Batch& batch : batches)
            maxCases = std::max(maxCases, static_cast<u32>(batch.cases.size()));
        Probe probe;
        probe.Initialize(maxCases);
        probe.MakePipeline(legacyWords, "CSFrustumCull", probe.legacy);
        probe.MakePipeline(residentWords, "CSGPUSceneFrustumCull", probe.resident);
        std::ofstream output(argv[4], std::ios::binary | std::ios::trunc);
        if (!output)
            throw std::runtime_error("Cannot open visibility output");
        for (const Batch& batch : batches)
        {
            probe.Dispatch(batch, false, output);
            probe.Dispatch(batch, true, output);
        }
        output.close();
        if (!output)
            throw std::runtime_error("Visibility output close failed");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
