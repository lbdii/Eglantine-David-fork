// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_driver_build_report.h"
#include "video_core/renderer_vulkan/vk_pipeline_binary_store.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {
constexpr std::array<char, 8> FileMagic{'E', 'G', 'L', 'P', 'B', 'I', 'N', '1'};
constexpr u32 RecordMagic = 0x31434552; // "REC1"

std::atomic<PipelineBinaryStore*> g_current{};

u64 HashKey(const u8* data, u32 size) {
    u64 h = 1469598103934665603ULL;
    for (u32 i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

bool HasLibraryState(const void* next) {
    for (auto* it = static_cast<const VkBaseInStructure*>(next); it != nullptr; it = it->pNext) {
        if (it->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR ||
            it->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT ||
            it->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR ||
            it->sType == VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR) {
            return true;
        }
    }
    return false;
}
} // namespace

struct PipelineBinaryStore::Impl {
    const Device& device;
    VkDevice handle;
    const vk::DeviceDispatch& dld;
    std::filesystem::path path;
    std::mutex mutex;
    std::FILE* file = nullptr;
    struct Entry {
        u64 offset;
        u32 key_size;
        std::array<u8, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR> key;
    };
    std::unordered_multimap<u64, Entry> index;
    std::atomic<u64> hits{}, misses{}, saved{}, failures{}, saved_bytes{};

    Impl(const Device& device_)
        : device{device_}, handle{*device_.GetLogical()}, dld{device_.GetDispatchLoader()} {}

    /// The binaries library parts were made from.
    struct Kept {
        std::vector<VkPipelineBinaryKHR> binaries;
        std::vector<std::vector<u8>> data;
    };
    std::vector<Kept> kept;

    ~Impl() {
        for (const Kept& item : kept) {
            for (const VkPipelineBinaryKHR binary : item.binaries) {
                dld.vkDestroyPipelineBinaryKHR(handle, binary, nullptr);
            }
        }
        if (file != nullptr) {
            std::fclose(file);
        }
    }

    void Log() {
        const u64 total = hits + misses;
        if (total != 0 && (((total & (total - 1)) == 0 && total >= 64) || (total > 4096 && total % 50 == 0))) {
            LOG_INFO(Render_Vulkan,
                     "Pipeline binaries: {} created from saved binaries, {} compiled ({} saved, "
                     "{} MiB on disk), {} failures",
                     hits.load(), misses.load(), saved.load(), saved_bytes.load() >> 20,
                     failures.load());
        }
    }

    bool OpenFile() {
        std::array<u8, VK_UUID_SIZE> uuid{};
        std::memcpy(uuid.data(), device.GetPhysical().GetProperties().pipelineCacheUUID,
                    VK_UUID_SIZE);
        const std::string name = Common::FS::PathToUTF8String(path);
        file = std::fopen(name.c_str(), "r+b");
        bool fresh = file == nullptr;
        if (!fresh) {
            std::array<char, 8> magic{};
            std::array<u8, VK_UUID_SIZE> file_uuid{};
            if (std::fread(magic.data(), 1, magic.size(), file) != magic.size() ||
                std::fread(file_uuid.data(), 1, file_uuid.size(), file) != file_uuid.size() ||
                magic != FileMagic || file_uuid != uuid) {
                LOG_INFO(Render_Vulkan, "Pipeline binaries: driver or format changed, starting a "
                                        "new store");
                std::fclose(file);
                fresh = true;
            }
        }
        if (fresh) {
            file = std::fopen(name.c_str(), "w+b");
            if (file == nullptr) {
                return false;
            }
            std::fwrite(FileMagic.data(), 1, FileMagic.size(), file);
            std::fwrite(uuid.data(), 1, uuid.size(), file);
            std::fflush(file);
            return true;
        }
        // Index the records; a record cut short (the emulator stopped while writing) ends the scan
        // and is written over.
        u64 offset = FileMagic.size() + VK_UUID_SIZE;
        u64 good_end = offset;
        size_t count = 0;
        for (;;) {
            _fseeki64(file, static_cast<long long>(offset), SEEK_SET);
            u32 magic{}, key_size{}, binaries{};
            Entry entry{};
            if (std::fread(&magic, 4, 1, file) != 1 || magic != RecordMagic ||
                std::fread(&key_size, 4, 1, file) != 1 ||
                key_size > VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR ||
                std::fread(entry.key.data(), 1, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR, file) !=
                    VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR ||
                std::fread(&binaries, 4, 1, file) != 1 || binaries == 0 || binaries > 64) {
                break;
            }
            u64 pos = offset + 12 + VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
            bool ok = true;
            for (u32 i = 0; i < binaries && ok; ++i) {
                _fseeki64(file, static_cast<long long>(pos + 4 +
                                                             VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR),
                               SEEK_SET);
                u64 size{};
                ok = std::fread(&size, 8, 1, file) == 1 && size < (1ULL << 30);
                pos += 4 + VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR + 8 + size;
            }
            _fseeki64(file, 0, SEEK_END);
            const u64 end = static_cast<u64>(_ftelli64(file));
            if (!ok || pos > end) {
                break;
            }
            entry.offset = offset;
            entry.key_size = key_size;
            index.emplace(HashKey(entry.key.data(), key_size), entry);
            ++count;
            offset = pos;
            good_end = pos;
        }
        _fseeki64(file, static_cast<long long>(good_end), SEEK_SET);
        saved_bytes = good_end;
        LOG_INFO(Render_Vulkan, "Pipeline binaries: {} saved pipelines ({} MiB) in {}", count,
                 good_end >> 20, name);
        return true;
    }

    bool GetKey(const void* ci, VkPipelineBinaryKeyKHR& key) {
        const VkPipelineCreateInfoKHR info{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_INFO_KHR,
            .pNext = const_cast<void*>(ci),
        };
        key = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
        return dld.vkGetPipelineKeyKHR(handle, &info, &key) == VK_SUCCESS && key.keySize != 0 &&
               key.keySize <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
    }

    /// Reads a saved pipeline's binaries; false when it is not saved.
    bool Load(const VkPipelineBinaryKeyKHR& key, std::vector<VkPipelineBinaryKeyKHR>& keys,
              std::vector<std::vector<u8>>& datas) {
        std::scoped_lock lock{mutex};
        const auto [begin, end] = index.equal_range(HashKey(key.key, key.keySize));
        for (auto it = begin; it != end; ++it) {
            const Entry& entry = it->second;
            if (entry.key_size != key.keySize ||
                std::memcmp(entry.key.data(), key.key, key.keySize) != 0) {
                continue;
            }
            _fseeki64(file,
                           static_cast<long long>(entry.offset + 8 +
                                                  VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR),
                           SEEK_SET);
            u32 binaries{};
            if (std::fread(&binaries, 4, 1, file) != 1) {
                return false;
            }
            keys.resize(binaries);
            datas.resize(binaries);
            for (u32 i = 0; i < binaries; ++i) {
                VkPipelineBinaryKeyKHR& binary_key = keys[i];
                binary_key = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
                u64 size{};
                if (std::fread(&binary_key.keySize, 4, 1, file) != 1 ||
                    std::fread(binary_key.key, 1, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR, file) !=
                        VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR ||
                    std::fread(&size, 8, 1, file) != 1) {
                    return false;
                }
                datas[i].resize(size);
                if (size != 0 && std::fread(datas[i].data(), 1, size, file) != size) {
                    return false;
                }
            }
            return true;
        }
        return false;
    }

    bool Contains(const VkPipelineBinaryKeyKHR& key) {
        std::scoped_lock lock{mutex};
        const auto [begin, end] = index.equal_range(HashKey(key.key, key.keySize));
        return std::any_of(begin, end, [&](const auto& item) {
            return item.second.key_size == key.keySize &&
                   std::memcmp(item.second.key.data(), key.key, key.keySize) == 0;
        });
    }

    void Save(const VkPipelineBinaryKeyKHR& key, VkPipeline pipeline) {
        VkPipelineBinaryCreateInfoKHR create{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR,
            .pipeline = pipeline,
        };
        VkPipelineBinaryHandlesInfoKHR handles{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR,
        };
        if (dld.vkCreatePipelineBinariesKHR(handle, &create, nullptr, &handles) != VK_SUCCESS ||
            handles.pipelineBinaryCount == 0 || handles.pipelineBinaryCount > 64) {
            ++failures;
            return;
        }
        std::vector<VkPipelineBinaryKHR> binaries(handles.pipelineBinaryCount);
        handles.pPipelineBinaries = binaries.data();
        const VkResult created = dld.vkCreatePipelineBinariesKHR(handle, &create, nullptr, &handles);
        const VkReleaseCapturedPipelineDataInfoKHR release{
            .sType = VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR,
            .pipeline = pipeline,
        };
        dld.vkReleaseCapturedPipelineDataKHR(handle, &release, nullptr);
        if (created != VK_SUCCESS) {
            ++failures;
            return;
        }
        std::vector<VkPipelineBinaryKeyKHR> keys(binaries.size());
        std::vector<std::vector<u8>> datas(binaries.size());
        bool ok = true;
        for (size_t i = 0; i < binaries.size() && ok; ++i) {
            const VkPipelineBinaryDataInfoKHR info{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR,
                .pipelineBinary = binaries[i],
            };
            keys[i] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
            size_t size = 0;
            ok = dld.vkGetPipelineBinaryDataKHR(handle, &info, &keys[i], &size, nullptr) ==
                     VK_SUCCESS &&
                 size != 0;
            if (ok) {
                datas[i].resize(size);
                ok = dld.vkGetPipelineBinaryDataKHR(handle, &info, &keys[i], &size,
                                                    datas[i].data()) == VK_SUCCESS;
            }
        }
        for (VkPipelineBinaryKHR binary : binaries) {
            dld.vkDestroyPipelineBinaryKHR(handle, binary, nullptr);
        }
        if (!ok) {
            ++failures;
            return;
        }
        std::scoped_lock lock{mutex};
        // Two threads may have compiled the same one.
        const u64 key_hash = HashKey(key.key, key.keySize);
        const auto [same_begin, same_end] = index.equal_range(key_hash);
        if (std::any_of(same_begin, same_end, [&](const auto& item) {
                return item.second.key_size == key.keySize &&
                       std::memcmp(item.second.key.data(), key.key, key.keySize) == 0;
            })) {
            return;
        }
        _fseeki64(file, 0, SEEK_END);
        Entry entry{};
        entry.offset = static_cast<u64>(_ftelli64(file));
        entry.key_size = key.keySize;
        std::memcpy(entry.key.data(), key.key, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR);
        const u32 count = static_cast<u32>(keys.size());
        std::fwrite(&RecordMagic, 4, 1, file);
        std::fwrite(&entry.key_size, 4, 1, file);
        std::fwrite(entry.key.data(), 1, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR, file);
        std::fwrite(&count, 4, 1, file);
        u64 bytes = 12 + VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
        for (size_t i = 0; i < keys.size(); ++i) {
            const u64 size = datas[i].size();
            std::fwrite(&keys[i].keySize, 4, 1, file);
            std::fwrite(keys[i].key, 1, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR, file);
            std::fwrite(&size, 8, 1, file);
            std::fwrite(datas[i].data(), 1, size, file);
            bytes += 4 + VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR + 8 + size;
        }
        std::fflush(file);
        index.emplace(HashKey(entry.key.data(), entry.key_size), entry);
        ++saved;
        saved_bytes += bytes;
    }

    template <typename CreateInfo, typename CreateFn>
    vk::Pipeline Create(const CreateInfo& ci, VkPipelineCache cache, CreateFn&& create,
                        bool library = false, bool saved_only = false, u64* key_out = nullptr) {
        VkPipelineBinaryKeyKHR key{};
        if ((!library &&
             ((ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0 || HasLibraryState(ci.pNext))) ||
            !GetKey(&ci, key)) {
            return saved_only ? vk::Pipeline{} : create(ci, cache);
        }
        if (key_out != nullptr) {
            *key_out = HashKey(key.key, key.keySize);
        }
        DriverBuildReport::CurrentProbe().key = HashKey(key.key, key.keySize);
        std::vector<VkPipelineBinaryKeyKHR> keys;
        std::vector<std::vector<u8>> datas;
        if (Load(key, keys, datas)) {
            std::vector<VkPipelineBinaryDataKHR> data_refs(datas.size());
            for (size_t i = 0; i < datas.size(); ++i) {
                data_refs[i].dataSize = datas[i].size();
                data_refs[i].pData = datas[i].data();
            }
            const VkPipelineBinaryKeysAndDataKHR keys_and_data{
                .binaryCount = static_cast<u32>(keys.size()),
                .pPipelineBinaryKeys = keys.data(),
                .pPipelineBinaryData = data_refs.data(),
            };
            const VkPipelineBinaryCreateInfoKHR binary_create{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR,
                .pKeysAndDataInfo = &keys_and_data,
            };
            std::vector<VkPipelineBinaryKHR> binaries(keys.size());
            VkPipelineBinaryHandlesInfoKHR handles{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR,
                .pipelineBinaryCount = static_cast<u32>(binaries.size()),
                .pPipelineBinaries = binaries.data(),
            };
            if (dld.vkCreatePipelineBinariesKHR(handle, &binary_create, nullptr, &handles) ==
                VK_SUCCESS) {
                const VkPipelineBinaryInfoKHR binary_info{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR,
                    .pNext = ci.pNext,
                    .binaryCount = handles.pipelineBinaryCount,
                    .pPipelineBinaries = binaries.data(),
                };
                CreateInfo with_binary = ci;
                with_binary.pNext = &binary_info;
                vk::Pipeline pipeline;
                try {
                    pipeline = create(with_binary, VK_NULL_HANDLE);
                } catch (const vk::Exception&) {
                    pipeline = vk::Pipeline{};
                }
                if (library && pipeline) {
                    // A library part is linked later: whatever the driver still reads of its
                    // binaries stays (about 15 KiB a part).
                    std::scoped_lock lock{mutex};
                    kept.push_back({std::move(binaries), std::move(datas)});
                } else {
                    for (u32 i = 0; i < handles.pipelineBinaryCount; ++i) {
                        dld.vkDestroyPipelineBinaryKHR(handle, binaries[i], nullptr);
                    }
                }
                if (pipeline) {
                    ++hits;
                    Log();
                    return pipeline;
                }
            }
            ++failures;
        }
        if (saved_only) {
            return {};
        }
        // Compile with the data captured, then keep its binaries.
        const VkPipelineCreateFlags2CreateInfoKHR flags2{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR,
            .pNext = ci.pNext,
            .flags = static_cast<VkPipelineCreateFlags2KHR>(ci.flags) |
                     VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR,
        };
        CreateInfo capture = ci;
        capture.pNext = &flags2;
        vk::Pipeline pipeline = create(capture, cache);
        ++misses;
        if (pipeline) {
            Save(key, *pipeline);
        }
        Log();
        return pipeline;
    }
};

PipelineBinaryStore::PipelineBinaryStore(std::unique_ptr<Impl> impl_) : impl{std::move(impl_)} {}
PipelineBinaryStore::~PipelineBinaryStore() {
    if (g_current.load() == this) {
        g_current.store(nullptr);
    }
}

std::unique_ptr<PipelineBinaryStore> PipelineBinaryStore::Open(const Device& device,
                                                               const std::filesystem::path& path) {
    const char* env = std::getenv("EDEN_NX2_PIPELINE_BINARY");
    if ((env != nullptr && env[0] == '0') || !device.IsKhrPipelineBinarySupported() ||
        !device.IsKhrMaintenance5Supported()) {
        return nullptr;
    }
    // v435: NVIDIA's driver keeps a buffer of 2 MiB for as long as each pipeline made from a binary
    // lives: 8.3 GiB for the 3725 of a saved Ocarina of Time cache, on a laptop of 16. Its own disk
    // cache makes them in 0.6 ms each instead of 7.8, and gives the memory back.
    if (env == nullptr && device.GetDriverID() == VK_DRIVER_ID_NVIDIA_PROPRIETARY) {
        LOG_INFO(Render_Vulkan, "Pipeline binaries: left to the driver's own cache");
        return nullptr;
    }
    const auto& dld = device.GetDispatchLoader();
    if (dld.vkGetPipelineKeyKHR == nullptr || dld.vkCreatePipelineBinariesKHR == nullptr ||
        dld.vkGetPipelineBinaryDataKHR == nullptr || dld.vkDestroyPipelineBinaryKHR == nullptr ||
        dld.vkReleaseCapturedPipelineDataKHR == nullptr) {
        LOG_WARNING(Render_Vulkan, "Pipeline binaries: entry points missing");
        return nullptr;
    }
    auto impl = std::make_unique<Impl>(device);
    impl->path = path;
    if (!impl->OpenFile()) {
        LOG_WARNING(Render_Vulkan, "Pipeline binaries: could not open {}",
                    Common::FS::PathToUTF8String(path));
        return nullptr;
    }
    return std::unique_ptr<PipelineBinaryStore>(new PipelineBinaryStore(std::move(impl)));
}

vk::Pipeline PipelineBinaryStore::CreateGraphics(const VkGraphicsPipelineCreateInfo& ci,
                                                 VkPipelineCache cache) {
    return impl->Create(ci, cache,
                        [this](const VkGraphicsPipelineCreateInfo& info, VkPipelineCache c) {
                            return impl->device.GetLogical().CreateGraphicsPipeline(info, c);
                        });
}

vk::Pipeline PipelineBinaryStore::CreateCompute(const VkComputePipelineCreateInfo& ci,
                                                VkPipelineCache cache) {
    return impl->Create(ci, cache,
                        [this](const VkComputePipelineCreateInfo& info, VkPipelineCache c) {
                            return impl->device.GetLogical().CreateComputePipeline(info, c);
                        });
}

vk::Pipeline PipelineBinaryStore::CreateLibrary(const VkGraphicsPipelineCreateInfo& ci,
                                                bool saved_only, u64* key) {
    return impl->Create(
        ci, VK_NULL_HANDLE,
        [this](const VkGraphicsPipelineCreateInfo& info, VkPipelineCache c) {
            return impl->device.GetLogical().CreateGraphicsPipeline(info, c);
        },
        true, saved_only, key);
}

bool PipelineBinaryStore::SaveLibrary(const VkGraphicsPipelineCreateInfo& ci, u64* key_out) {
    VkPipelineBinaryKeyKHR key{};
    if (!impl->GetKey(&ci, key)) {
        return false;
    }
    if (key_out != nullptr) {
        *key_out = HashKey(key.key, key.keySize);
    }
    if (impl->Contains(key)) {
        return true;
    }
    static_cast<void>(CreateLibrary(ci, false));
    return impl->Contains(key);
}

bool PipelineBinaryStore::Has(const VkGraphicsPipelineCreateInfo& ci) {
    VkPipelineBinaryKeyKHR key{};
    return (ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) == 0 && !HasLibraryState(ci.pNext) &&
           impl->GetKey(&ci, key) && impl->Contains(key);
}

PipelineBinaryStore* PipelineBinaryStore::Instance() {
    return g_current.load(std::memory_order_acquire);
}

PipelineBinaryStore* PipelineBinaryStore::Current() {
    // The precache keeps its work in the driver's own cache: these are never bound, and saving
    // thousands of them would fill the disk.
    if (DriverBuildReport::OnPrecacheThread() && !DriverBuildReport::CurrentProbe().capture) {
        return nullptr;
    }
    return g_current.load(std::memory_order_acquire);
}

void PipelineBinaryStore::SetCurrent(PipelineBinaryStore* store) {
    g_current.store(store, std::memory_order_release);
}

} // namespace Vulkan
