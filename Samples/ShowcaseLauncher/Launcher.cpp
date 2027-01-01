#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RVX
{
namespace
{
    namespace FS = std::filesystem;
    using Json = nlohmann::json;
    using Microsoft::WRL::ComPtr;

    enum class Group : unsigned int { Showcase, Lab, Benchmark, Validation };
    constexpr bool ShowGroup(Group group, bool developer) noexcept
    {
        return developer || group == Group::Showcase;
    }

    enum Control : int
    {
        Tabs = 100, Scenes, View, Profile, Backend, Resolution, Tour, Launch, OpenResults, PipelineSubmission
    };
    constexpr COLORREF Paper = RGB(246, 243, 234);
    constexpr COLORREF Ink = RGB(26, 43, 40);
    constexpr COLORREF Quiet = RGB(70, 85, 81);
    constexpr COLORREF Matte = RGB(29, 45, 42);
    constexpr COLORREF Rule = RGB(209, 210, 194);
    constexpr UINT_PTR RVX_CHILD_TIMER = 1;

    struct SceneEntry
    {
        std::wstring id;
        std::wstring sample;
        std::wstring title;
        std::wstring description;
        Group group = Group::Showcase;
        std::wstring package;
        std::wstring pipeline;
        std::wstring quality;
        std::vector<std::wstring> views;
        FS::path preview;
    };

    struct SceneRoute
    {
        const wchar_t* label;
        bool forwardPlus;
        bool gpuDriven;
    };

    // Index zero always preserves the pipeline chosen by the staged catalog.
    constexpr std::array<SceneRoute, 4> Routes{{
        {L"Deferred / Direct", false, false},
        {L"Deferred / GPU Driven", false, true},
        {L"Forward+ / Direct", true, false},
        {L"Forward+ / GPU Driven", true, true}
    }};

    constexpr bool ShowRouteControl(Group group, bool developer) noexcept
    {
        return developer && (group == Group::Showcase || group == Group::Benchmark);
    }

    struct GalleryProfile
    {
        const wchar_t* label;
        const wchar_t* presentation;
        const wchar_t* sceneGI;
        const wchar_t* samples;
    };

    // Keep the original profiles first. The new choices append only Scene GI
    // arguments to a live showcase, never a benchmark or a named lab preset.
    constexpr std::array<GalleryProfile, 4> Profiles{{
        {L"Realtime", L"realtime", nullptr, nullptr},
        {L"Cinematic", L"cinematic", nullptr, nullptr},
        {L"Realtime + Scene GI", L"realtime", L"diffuse", L"1"},
        {L"Cinematic + Scene GI", L"cinematic", L"lit", L"2"}
    }};

    size_t ProfileCount(const SceneEntry& scene, size_t route)
    {
        const bool showcase = scene.group == Group::Showcase && scene.id == scene.sample &&
            !scene.package.empty() && (scene.id == L"authored-living-room" || scene.id == L"roadside-station" ||
                                      scene.id == L"rainfall-gorge" || scene.id == L"bistro-showcase");
        return showcase && scene.pipeline == L"deferred" && scene.quality == L"high" && route == 0
            ? Profiles.size() : 2u;
    }

    size_t RouteCount(const SceneEntry& scene, bool developer, size_t profile, bool vulkan)
    {
        if (!ShowRouteControl(scene.group, developer) || profile != 0 || vulkan ||
            (scene.group == Group::Showcase && scene.id != scene.sample) || scene.pipeline != L"deferred")
            return 1;
        if (scene.sample == L"bistro-showcase" || scene.sample == L"roadside-station" ||
            scene.sample == L"authored-living-room")
            return Routes.size();
        return 1;
    }

    struct SettingsLayout
    {
        int contentTop;
        int rowPitch;
        int rowCount;
    };

    constexpr SettingsLayout SettingsFor(bool developer, bool showRoute) noexcept
    {
        return {developer ? 135 : 89, showRoute ? 60 : 67, showRoute ? 5 : 4};
    }

    std::wstring Widen(std::string_view value)
    {
        if (value.empty())
            return {};
        const int count = static_cast<int>(value.size());
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            value.data(), count, nullptr, 0);
        if (length <= 0)
            throw std::runtime_error("Invalid UTF-8 in showcase data.");
        std::wstring result(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), count,
            result.data(), length);
        return result;
    }

    std::string ToUtf8(std::wstring_view value)
    {
        const int count = static_cast<int>(value.size());
        const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            value.data(), count, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0)
            throw std::runtime_error("Unable to encode launch arguments.");
        std::string utf8(static_cast<size_t>(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), count,
            utf8.data(), bytes, nullptr, nullptr);
        return utf8;
    }

    Json LoadJson(const FS::path& path)
    {
        std::error_code error;
        const auto size = FS::file_size(path, error);
        if (error || size == 0 || size > 4 * 1024 * 1024)
            throw std::runtime_error("Missing, empty or oversized JSON file.");
        std::ifstream stream(path, std::ios::binary);
        return Json::parse(stream);
    }

    bool IsToken(std::wstring_view token, bool uppercase = false)
    {
        return !token.empty() && token.size() <= 80 && token.front() != L'-' &&
            std::ranges::all_of(token, [uppercase](wchar_t c)
            {
                return (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' ||
                    (uppercase && c >= L'A' && c <= L'Z');
            });
    }

    bool IsPreviewPath(const FS::path& path)
    {
        return !path.empty() && !path.has_root_path() && path.extension() == L".png" &&
            std::ranges::none_of(path, [](const FS::path& component)
            {
                return component == L".." || component == L"." || component.empty() ||
                    component.native().find(L':') != std::wstring::npos;
            });
    }

    std::vector<SceneEntry> LoadCatalog(const FS::path& path)
    {
        const auto document = LoadJson(path);
        if (document.at("schema") != "RVX.ShowcaseCatalog" || document.at("schemaVersion") != 1)
            throw std::runtime_error("Unsupported showcase catalog version.");
        const auto& entries = document.at("scenes");
        if (!entries.is_array() || entries.empty() || entries.size() > 80)
            throw std::runtime_error("Invalid scene catalog size.");

        const std::map<std::string, Group> groups{
            {"showcase", Group::Showcase}, {"lab", Group::Lab},
            {"benchmark", Group::Benchmark}, {"validation", Group::Validation}
        };
        std::set<std::wstring> ids;
        std::vector<SceneEntry> result;
        for (const auto& entry : entries)
        {
            SceneEntry item;
            item.id = Widen(entry.at("id").get<std::string>());
            item.sample = Widen(entry.value("sample", entry.at("id").get<std::string>()));
            item.title = Widen(entry.at("title").get<std::string>());
            item.description = Widen(entry.at("description").get<std::string>());
            item.group = groups.at(entry.at("group").get<std::string>());
            item.package = Widen(entry.value("package", std::string{}));
            item.pipeline = Widen(entry.at("pipeline").get<std::string>());
            item.quality = Widen(entry.at("defaultQualityProfile").get<std::string>());
            item.preview = Widen(entry.value("preview", std::string{}));
            if (!IsToken(item.id) || !IsToken(item.sample) || !ids.insert(item.id).second || item.title.empty() ||
                item.title.size() > 80 || item.description.empty() || item.description.size() > 280 ||
                (!item.package.empty() && !IsToken(item.package, true)) ||
                (item.group == Group::Showcase && item.package.empty()) ||
                (!item.preview.empty() && !IsPreviewPath(item.preview)) ||
                (item.pipeline != L"deferred" && item.pipeline != L"forward-plus") ||
                (item.quality != L"low" && item.quality != L"medium" &&
                 item.quality != L"high" && item.quality != L"ultra"))
                throw std::runtime_error("Invalid or duplicate scene catalog entry.");

            const auto views = entry.at("views").get<std::vector<std::string>>();
            if (views.empty() || views.size() > 30)
                throw std::runtime_error("No valid camera bookmarks for the scene.");
            std::set<std::wstring> uniqueViews;
            for (const auto& view : views)
            {
                std::wstring wide = Widen(view);
                if (!IsToken(wide) || !uniqueViews.insert(wide).second)
                    throw std::runtime_error("Invalid or duplicate camera bookmark.");
                item.views.push_back(std::move(wide));
            }
            result.push_back(std::move(item));
        }
        for (const auto& entry : result)
        {
            if (entry.group != Group::Lab && entry.group != Group::Benchmark)
                continue;
            const auto base = std::find_if(result.begin(), result.end(), [&](const auto& candidate)
            {
                return candidate.group == Group::Showcase && candidate.id == entry.sample;
            });
            if (base == result.end() || base->sample != base->id || entry.package != base->package ||
                entry.preview.empty() || entry.preview != base->preview || entry.pipeline != base->pipeline ||
                entry.quality != base->quality || entry.views.size() != 1 ||
                std::find(base->views.begin(), base->views.end(), entry.views.front()) == base->views.end() ||
                (entry.group == Group::Benchmark && entry.views.front() != L"hero"))
                throw std::runtime_error("Invalid showcase alias or camera.");
        }
        return result;
    }

    std::wstring QuoteWindowsArgument(std::wstring_view argument)
    {
        std::wstring quoted(1, L'"');
        size_t backslashes = 0;
        for (wchar_t c : argument)
        {
            if (c == L'\\')
            {
                ++backslashes;
                continue;
            }
            quoted.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
            backslashes = 0;
            quoted.push_back(c);
        }
        quoted.append(backslashes * 2, L'\\');
        quoted.push_back(L'"');
        return quoted;
    }

    std::wstring CommandLine(const FS::path& host, const std::vector<std::wstring>& arguments)
    {
        std::wstring command = QuoteWindowsArgument(host.native());
        for (const auto& argument : arguments)
        {
            command.push_back(L' ');
            command += QuoteWindowsArgument(argument);
        }
        return command;
    }

    std::vector<std::wstring> LaunchArguments(const SceneEntry& scene, std::size_t view,
        size_t profile, bool tour, bool vulkan, unsigned int width, unsigned int height,
        const FS::path& shaderRoot, const FS::path& reportRoot,
        bool developer = false, size_t selectedRoute = 0)
    {
        if (profile >= ProfileCount(scene, selectedRoute))
            throw std::invalid_argument("The selected profile is unavailable for this scene and route.");
        if (Profiles[profile].sceneGI && tour && scene.sample == L"rainfall-gorge")
            throw std::invalid_argument("Rainfall Gorge does not support showcase tours. Choose the Walkthrough camera.");
        if (selectedRoute >= RouteCount(scene, developer, profile, vulkan))
            throw std::invalid_argument("The selected pipeline and submission path are unavailable for this scene.");
        const auto& route = Routes.at(selectedRoute);
        const bool benchmark = scene.group == Group::Benchmark;
        if (benchmark)
        {
            width = 2560;
            height = 1440;
        }
        std::vector<std::wstring> result{
            L"--sample", scene.sample, L"--backend", vulkan ? L"vulkan" : L"dx12",
            L"--pipeline", route.forwardPlus ? L"forward-plus" : scene.pipeline, L"--quality", scene.quality,
            L"--render-path", route.gpuDriven ? L"gpu-driven" : L"direct",
            L"--width", std::to_wstring(width), L"--height", std::to_wstring(height),
            L"--report", (reportRoot / L"sample.json").native()
        };
        if (!scene.package.empty())
            result.insert(result.end(), {L"--cooked-shader-root", shaderRoot.native()});
        if (scene.group == Group::Showcase)
            result.insert(result.end(), {L"--showcase-profile", Profiles[profile].presentation});
        else if (benchmark || (scene.group == Group::Lab && scene.id != L"room-gi"))
            result.insert(result.end(), {L"--showcase-profile", L"realtime"});
        if (scene.id == L"room-gi")
            result.insert(result.end(), {L"--room-gi", L"--room-exposure-ev100", L"1", L"--room-gi-seed", L"2603"});
        if (scene.group == Group::Showcase && tour)
            result.push_back(L"--showcase-tour");
        else
            result.insert(result.end(), {L"--view", scene.views.at(view)});
        const auto& selected = Profiles[profile];
        if (selected.sceneGI)
            result.insert(result.end(), {L"--scene-gi", selected.sceneGI, L"--scene-gi-samples", selected.samples});
        if (benchmark)
        {
            result.insert(result.end(), {L"--smoke", L"--frames", L"300", L"--wait-ready",
                L"--ready-timeout-ms", L"600000", L"--ready-max-frames", L"2400", L"--no-validation",
                L"--assessment-profile", L"benchmark", L"--assessment-report",
                (reportRoot / L"assessment.json").native(), L"--benchmark-frame-series",
                (reportRoot / L"benchmark-frames.json").native()});
        }
        return result;
    }

    FS::path ExecutablePath()
    {
        std::wstring buffer(32768, L'\0');
        const DWORD used = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (used == 0 || used >= buffer.size())
            throw std::runtime_error("Unable to locate the launcher executable.");
        buffer.resize(used);
        return buffer;
    }

    bool ExistingFile(const FS::path& path)
    {
        std::error_code error;
        return FS::is_regular_file(path, error);
    }

    bool ExistingDirectory(const FS::path& path)
    {
        std::error_code error;
        return FS::is_directory(path, error);
    }

    FS::path ResolvePreview(const FS::path& buildRoot, const FS::path& relative)
    {
        if (relative.empty())
            return {};
        std::error_code error;
        const auto absolute = FS::weakly_canonical(buildRoot / relative, error);
        if (error || !ExistingFile(absolute))
            return {};
        const auto canonicalRoot = FS::weakly_canonical(buildRoot, error);
        if (error || !IsPreviewPath(absolute.lexically_relative(canonicalRoot)))
            return {};
        return absolute;
    }

    struct Bitmap
    {
        BITMAPINFO info{};
        std::vector<BYTE> pixels;
        UINT width = 0;
        UINT height = 0;
    };

    Bitmap ReadPreview(IWICImagingFactory* factory, const FS::path& path)
    {
        Bitmap result;
        if (!factory || path.empty())
            return result;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnDemand, &decoder)) || FAILED(decoder->GetFrame(0, &frame)))
            return result;

        UINT width = 0, height = 0;
        if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
            width > 8192 || height > 8192)
            return result;
        ComPtr<IWICBitmapScaler> scaler;
        ComPtr<IWICFormatConverter> converter;
        const auto ratio = (std::min)(1.0, 1600.0 / (std::max)(width, height));
        const UINT scaledWidth = (std::max)(1u, static_cast<UINT>(width * ratio));
        const UINT scaledHeight = (std::max)(1u, static_cast<UINT>(height * ratio));
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(frame.Get(), scaledWidth, scaledHeight, WICBitmapInterpolationModeFant)) ||
            FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeFixedHalftone256)))
            return result;

        std::vector<BYTE> pixels(scaledWidth * scaledHeight * 4u);
        if (FAILED(converter->CopyPixels(nullptr, scaledWidth * 4, static_cast<UINT>(pixels.size()), pixels.data())))
            return result;
        result.width = scaledWidth;
        result.height = scaledHeight;
        result.pixels = std::move(pixels);
        result.info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        result.info.bmiHeader.biWidth = static_cast<LONG>(scaledWidth);
        result.info.bmiHeader.biHeight = -static_cast<LONG>(scaledHeight);
        result.info.bmiHeader.biPlanes = 1;
        result.info.bmiHeader.biBitCount = 32;
        result.info.bmiHeader.biCompression = BI_RGB;
        return result;
    }

    void DrawPreview(HDC dc, const RECT& rect, const Bitmap& bitmap)
    {
        if (bitmap.pixels.empty() || rect.right <= rect.left || rect.bottom <= rect.top)
            return;
        const double scale = (std::min)(static_cast<double>(rect.right - rect.left) / bitmap.width,
            static_cast<double>(rect.bottom - rect.top) / bitmap.height);
        const int w = static_cast<int>(bitmap.width * scale);
        const int h = static_cast<int>(bitmap.height * scale);
        const int x = rect.left + ((rect.right - rect.left) - w) / 2;
        const int y = rect.top + ((rect.bottom - rect.top) - h) / 2;
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchDIBits(dc, x, y, w, h, 0, 0, bitmap.width, bitmap.height,
            bitmap.pixels.data(), &bitmap.info, DIB_RGB_COLORS, SRCCOPY);
    }

    struct Handle
    {
        explicit Handle(HANDLE value = nullptr) noexcept : value(value) {}
        ~Handle()
        {
            if (*this)
                CloseHandle(value);
        }
        Handle(const Handle&) = delete;
        Handle& operator=(const Handle&) = delete;
        explicit operator bool() const noexcept
        {
            return value && value != INVALID_HANDLE_VALUE;
        }
        HANDLE Release() noexcept
        {
            HANDLE previous = value;
            value = nullptr;
            return previous;
        }
        HANDLE value = nullptr;
    };

    FS::path NewRunDirectory(const FS::path& buildRoot)
    {
        const auto directory = buildRoot / L"RealScene" / L"LauncherRuns";
        FS::create_directories(directory);
        const auto prefix = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        for (unsigned int attempt = 0; attempt < 20; ++attempt)
        {
            const auto path = directory / (prefix + L"-" + std::to_wstring(attempt));
            if (FS::create_directory(path))
                return path;
        }
        throw std::runtime_error("Unable to reserve a fresh output directory.");
    }

    // Bind the two reports to the reserved directory without mutating the
    // launcher environment or inheriting a validation session's provenance.
    std::vector<wchar_t> BenchmarkEnvironment(const std::wstring& runId)
    {
        std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> block(
            GetEnvironmentStringsW(), FreeEnvironmentStringsW);
        if (!block)
            throw std::runtime_error("Unable to prepare the benchmark environment.");
        constexpr const wchar_t* excluded[] = {
            L"RVX_VALIDATION_SOURCE_COMMIT", L"RVX_VALIDATION_PRESET", L"RVX_VALIDATION_RUN_ID",
            L"RVX_DX12_DEBUG_QUEUE_REPORT_PATH", L"RVX_VULKAN_VALIDATION_REPORT_PATH",
            L"RVX_SHOWCASE_SETUP_TIMING"
        };
        std::vector<std::wstring> entries;
        for (const auto* p = block.get(); *p; p += std::wcslen(p) + 1)
        {
            const std::wstring entry(p);
            const auto name = entry.substr(0, entry.find(L'='));
            if (std::ranges::none_of(excluded, [&](const auto* key) { return _wcsicmp(name.c_str(), key) == 0; }))
                entries.push_back(entry);
        }
        entries.push_back(L"RVX_VALIDATION_RUN_ID=" + runId);
        std::ranges::sort(entries, [](const auto& a, const auto& b)
        {
            return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        });
        std::vector<wchar_t> result;
        for (const auto& entry : entries)
            result.insert(result.end(), entry.c_str(), entry.c_str() + entry.size() + 1);
        result.push_back(L'\0');
        return result;
    }

    HANDLE LaunchHost(const FS::path& host, const std::vector<std::wstring>& arguments,
        const FS::path& output, bool benchmark)
    {
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        const auto logPath = output / L"host.log";
        Handle log(CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        Handle emptyInput(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!log || !emptyInput)
            throw std::runtime_error("Unable to open the scene log.");

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = emptyInput.value;
        startup.hStdOutput = log.value;
        startup.hStdError = log.value;
        PROCESS_INFORMATION process{};
        std::wstring command = CommandLine(host, arguments);
        auto environment = benchmark ? BenchmarkEnvironment(output.filename().native()) : std::vector<wchar_t>{};
        if (!CreateProcessW(host.c_str(), command.data(), nullptr, nullptr, TRUE,
                CREATE_NO_WINDOW | (benchmark ? CREATE_UNICODE_ENVIRONMENT : 0),
                benchmark ? environment.data() : nullptr, host.parent_path().c_str(), &startup, &process))
        {
            const auto error = GetLastError();
            throw std::runtime_error("Unable to start the scene host (Windows error " +
                std::to_string(error) + ").");
        }
        CloseHandle(process.hThread);
        return process.hProcess;
    }

    struct BenchmarkRequest
    {
        std::string sample;
        std::string backend;
        std::string pipeline;
        std::string path;
        std::string runId;
    };

    uint64_t Counter(const Json& value)
    {
        if (!value.is_number_unsigned())
            throw std::runtime_error("Missing or invalid benchmark counter.");
        return value.get<uint64_t>();
    }

    void ValidateSubmission(bool indirect, uint64_t direct, uint64_t batches, uint64_t sources,
                            const Json& observed)
    {
        if (indirect)
        {
            // Count-buffer submissions may have no CPU-observed draw count.
            if (direct == 0 && batches > 0 && sources >= batches &&
                (observed.is_null() || (Counter(observed) > 0 && Counter(observed) <= batches)))
                return;
        }
        else if (direct > 0 && batches == 0 && sources == 0 && Counter(observed) == direct)
            return;
        throw std::runtime_error("Mixed or missing opaque draw submissions.");
    }

    std::string ValidateBenchmarkReports(const BenchmarkRequest& request, const Json& sample,
                                         const Json& assessment)
    {
        const auto& fingerprint = assessment.at("metadata").at("fingerprint");
        const auto configuration = fingerprint.at("renderConfiguration").get<std::string>() + "|";
        if (sample.at("schemaId") != "RVX.SampleReport" || sample.at("pass") != true ||
            sample.at("readiness").at("ready") != true || sample.at("assessment").at("pass") != true ||
            sample.at("sampleName") != request.sample || sample.at("validationRunId") != request.runId ||
            sample.at("requestedBackend") != request.backend || sample.at("backend") != request.backend ||
            sample.at("showcaseProfile") != "realtime" || sample.at("quality") != "high" ||
            sample.at("width") != 2560 || sample.at("height") != 1440 ||
            sample.at("fallbackReasons") != Json::array() ||
            sample.at("requestedRenderPath") != request.path || sample.at("actualRenderPath") != request.path ||
            assessment.at("schema") != "RVX.FrameworkAssessmentReport" || assessment.at("schemaVersion") != 2 ||
            assessment.at("blocked") != false || fingerprint.at("sampleId") != request.sample ||
            fingerprint.at("backend") != request.backend ||
            !configuration.starts_with(request.pipeline + "|" + request.path + "|high|2560x1440|") ||
            configuration.find("|view=hero|") == std::string::npos ||
            configuration.find("|validation=off|") == std::string::npos ||
            configuration.find("|assessment-profile=benchmark|") == std::string::npos)
            throw std::runtime_error("Benchmark failed or the scene, pipeline or submission path changed.");

        const auto& d = sample.at("renderDiagnostics");
        const bool indirect = request.path == "gpu-driven";
        const auto tier = d.at("renderPolicyExecutedTier").get<std::string>();
        const auto batches = Counter(d.at("gpuDrivenOpaqueIndirectBatchCount"));
        const auto count = Counter(d.at("opaqueExecutedDrawCount"));
        const bool available = d.at("opaqueExecutedDrawCountAvailable").get<bool>();
        if (d.at("renderPolicySelectedTier") != tier || d.at("renderPolicyTierFallbackReason") != "None" ||
            d.at("opaqueExecutionCompleted") != true ||
            (indirect ? tier != "IndirectGrouped" && tier != "GPUResidentScene" : tier != "Direct") ||
            d.at("gpuDrivenRequestedMode") != (indirect ? "ForceEnabled" : "ForceDisabled") ||
            d.at("gpuDrivenEnabled") != indirect || d.at("gpuDrivenOpaqueIndirectSubmitted") != indirect ||
            d.at("gpuDrivenOpaqueIndirectRequested") != indirect || d.at("gpuDrivenOpaqueIndirectEligible") != indirect ||
            (indirect && (d.at("gpuDrivenGraphPassAdded") != true || d.at("gpuDrivenGraphPassRecorded") != true ||
                          d.at("gpuDrivenExecutionRecorded") != true)) ||
            Counter(d.at("gpuDrivenOpaqueIndirectDrawUpperBound")) != batches || (!available && count != 0))
            throw std::runtime_error("Submission tier fell back or execution was not confirmed.");
        ValidateSubmission(indirect, Counter(d.at("gpuDrivenOpaqueDirectDrawCount")), batches,
                           Counter(d.at("gpuDrivenOpaqueSubmittedSourcePacketCount")),
                           available ? Json(count) : Json(nullptr));
        return tier;
    }

    std::wstring BenchmarkSummary(const BenchmarkRequest& request, const Json& sample,
                                  const Json& assessment, const Json& series)
    {
        const auto tier = ValidateBenchmarkReports(request, sample, assessment);
        const auto& rows = series.at("rows");
        constexpr size_t frames = 300;
        if (series.at("schema") != "RVX.SampleBenchmarkFrameSeries" || series.at("schemaVersion") != 1 ||
            series.at("runId") != request.runId || series.at("sample") != request.sample ||
            series.at("view") != "hero" || series.at("showcaseProfile") != "realtime" ||
            series.at("renderPath") != request.path || Counter(series.at("surfaceGeneration")) == 0 ||
            series.at("presentIntervalClock") != "render-steady-clock-present-return" ||
            series.at("warmupFrames") != 60 || series.at("requestedMeasuredFrames") != frames ||
            series.at("cpuSampleCount") != frames || series.at("gpuSampleCount") != frames ||
            !rows.is_array() || rows.size() != frames)
            throw std::runtime_error("Incomplete or mismatched benchmark series. Expected 300 CPU and GPU frames.");

        std::array<double, frames> intervals{}, gpuTimes{};
        double totalNs = 0.0, cpuNs = 0.0;
        uint64_t previous = 0, completion = 0, frequency = 0, bits = 0;
        for (size_t i = 0; i < frames; ++i)
        {
            const auto& frame = rows.at(i);
            const auto& lane = frame.at("submission");
            if (lane.at("selectedTier") != tier || lane.at("executedTier") != tier ||
                lane.at("tierFallbackReason") != "None")
                throw std::runtime_error("A measured frame changed tier or used a fallback.");
            ValidateSubmission(request.path == "gpu-driven", Counter(lane.at("directOpaqueDraws")),
                Counter(lane.at("indirectOpaqueBatches")), Counter(lane.at("indirectSourcePackets")),
                frame.at("work").at("opaqueDraws"));

            const auto sequence = Counter(frame.at("sourceFrameSequence"));
            const auto interval = Counter(frame.at("presentIntervalNs"));
            const auto cpu = Counter(frame.at("cpuNs").at("accepted"));
            if (frame.at("tick") != 61 + i || !sequence || (i && sequence != previous + 1) || !interval || !cpu ||
                sequence > Counter(sample.at("presentedFrameSequence")))
                throw std::runtime_error("Missing or discontinuous CPU or presentation timings.");
            previous = sequence;
            totalNs += static_cast<double>(interval);
            intervals[i] = static_cast<double>(interval) / 1.0e6;
            cpuNs += static_cast<double>(cpu);

            const auto& gpu = frame.at("gpu");
            if (!gpu.is_object() || !gpu.at("terminalCriticalPathMs").is_number())
                throw std::runtime_error("Missing GPU timing for a measured frame.");
            if (!i)
            {
                frequency = Counter(gpu.at("timestampFrequency"));
                bits = Counter(gpu.at("timestampValidBits"));
            }
            const auto start = Counter(gpu.at("startTimestamp"));
            const auto end = Counter(gpu.at("endTimestamp"));
            const auto ticks = Counter(gpu.at("elapsedTimestampTicks"));
            const auto value = Counter(gpu.at("completionValue"));
            const double ms = gpu.at("terminalCriticalPathMs").get<double>();
            if (!frequency || !bits || bits > 64 || value <= completion || !ticks ||
                (bits == 64 && end < start) ||
                ((end - start) & (std::numeric_limits<uint64_t>::max() >> (64 - bits))) != ticks ||
                Counter(gpu.at("timestampFrequency")) != frequency || Counter(gpu.at("timestampValidBits")) != bits ||
                !std::isfinite(ms) || ms <= 0.0 ||
                std::abs(static_cast<double>(ticks) * 1000.0 / static_cast<double>(frequency) - ms) > 1.0e-6)
                throw std::runtime_error("Invalid GPU timestamp or completion evidence.");
            completion = value;
            gpuTimes[i] = ms;
        }

        if (previous != Counter(sample.at("presentedFrameSequence")))
            throw std::runtime_error("Benchmark does not end on the reported presentation.");
        std::ranges::sort(intervals);
        std::ranges::sort(gpuTimes);
        constexpr size_t p95 = (frames * 95 + 99) / 100 - 1;
        wchar_t result[196]{};
        swprintf_s(result, std::size(result),
            L"300 frames    %.1f FPS    Present P95 %.2f ms    Render CPU avg %.2f ms    GPU terminal P95 %.2f ms",
            1.0e9 * frames / totalNs, intervals[p95], cpuNs / (1.0e6 * frames), gpuTimes[p95]);
        return result;
    }

    std::wstring BookmarkLabel(const std::wstring& name)
    {
        std::wstring formatted = name;
        bool next = true;
        for (wchar_t& c : formatted)
        {
            if (c == L'-')
            {
                c = L' ';
                next = true;
            }
            else if (next)
            {
                if (c >= L'a' && c <= L'z')
                    c = static_cast<wchar_t>(c - L'a' + L'A');
                next = false;
            }
        }
        return formatted;
    }

    class ShowcaseWindow final
    {
    public:
        ShowcaseWindow(FS::path directory, std::vector<SceneEntry> entries,
            bool developer, IWICImagingFactory* imageFactory)
            : m_directory(std::move(directory)),
              m_entries(std::move(entries)),
              m_developer(developer),
              m_imageFactory(imageFactory),
              m_paper(CreateSolidBrush(Paper)),
              m_matte(CreateSolidBrush(Matte)),
              m_rule(CreateSolidBrush(Rule))
        {
            const bool configDirectory = m_directory.filename() != L"ShowcaseLauncher";
            const auto launcherDirectory = configDirectory ? m_directory.parent_path() : m_directory;
            m_samplesRoot = launcherDirectory.parent_path();
            m_buildRoot = m_samplesRoot.parent_path();
            if (configDirectory)
                m_configuration = m_directory.filename();
            m_previews.resize(m_entries.size());
        }

        ~ShowcaseWindow()
        {
            if (m_thumbnails)
                ImageList_Destroy(m_thumbnails);
            for (auto font : {m_body, m_heading, m_brand})
                if (font)
                    DeleteObject(font);
            for (auto brush : {m_paper, m_matte, m_rule})
                DeleteObject(brush);
        }

        static LRESULT CALLBACK Dispatch(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
        {
            if (message == WM_NCCREATE)
            {
                auto* self = static_cast<ShowcaseWindow*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
                self->m_window = window;
                SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            }
            auto* self = reinterpret_cast<ShowcaseWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            if (!self)
                return DefWindowProcW(window, message, wParam, lParam);
            try
            {
                return self->OnMessage(message, wParam, lParam);
            }
            catch (const std::exception& error)
            {
                const std::wstring detail = Widen(error.what());
                if (message == WM_CREATE)
                {
                    MessageBoxW(window, detail.c_str(), L"RenderVerseX", MB_OK | MB_ICONERROR);
                    return -1;
                }
                self->SetStatus(detail);
                return 0;
            }
        }

    private:
        int Scale(int value) const noexcept
        {
            return MulDiv(value, static_cast<int>(m_dpi), 96);
        }

        HWND CreateControl(const wchar_t* kind, const wchar_t* title, DWORD styles, int id = 0)
        {
            const HWND window = CreateWindowExW(0, kind, title, WS_CHILD | WS_VISIBLE | styles,
                0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                GetModuleHandleW(nullptr), nullptr);
            if (!window)
                throw std::runtime_error("Unable to create a launcher control.");
            return window;
        }

        void SetFonts()
        {
            const HFONT body = CreateFontW(-Scale(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH, L"Segoe UI");
            const HFONT heading = CreateFontW(-Scale(30), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                FF_ROMAN, L"Georgia");
            const HFONT brand = CreateFontW(-Scale(36), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                FF_ROMAN, L"Georgia");
            for (HWND window : {m_tabs, m_scenes, m_view, m_profile, m_backend, m_resolution,
                    m_routeLabel, m_route, m_tour, m_launch, m_openResults, m_description, m_status})
                if (window)
                    SendMessageW(window, WM_SETFONT, reinterpret_cast<WPARAM>(body), TRUE);
            for (HWND label : m_labels)
                SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(body), TRUE);
            SendMessageW(m_title, WM_SETFONT, reinterpret_cast<WPARAM>(heading), TRUE);
            for (HFONT font : {m_body, m_heading, m_brand})
                if (font)
                    DeleteObject(font);
            m_body = body;
            m_heading = heading;
            m_brand = brand;
        }

        void Initialize()
        {
            m_dpi = GetDpiForWindow(m_window);
            if (m_developer)
            {
                m_tabs = CreateControl(WC_TABCONTROLW, L"Sections", WS_TABSTOP | TCS_SINGLELINE, Tabs);
                const std::array<const wchar_t*, 4> groups{L"Showcase", L"Rendering Lab", L"Benchmark", L"Validation"};
                for (size_t index = 0; index < groups.size(); ++index)
                {
                    if (!ShowGroup(static_cast<Group>(index), m_developer))
                        continue;
                    TCITEMW item{};
                    item.mask = TCIF_TEXT;
                    item.pszText = const_cast<wchar_t*>(groups[index]);
                    TabCtrl_InsertItem(m_tabs, static_cast<int>(index), &item);
                }
            }
            m_scenes = CreateControl(WC_LISTVIEWW, L"Scenes", WS_TABSTOP | LVS_REPORT |
                LVS_NOCOLUMNHEADER | LVS_SINGLESEL | LVS_SHOWSELALWAYS, Scenes);
            ListView_SetExtendedListViewStyle(m_scenes, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            ListView_SetBkColor(m_scenes, Paper);
            ListView_SetTextBkColor(m_scenes, Paper);
            ListView_SetTextColor(m_scenes, Ink);
            LVCOLUMNW column{};
            column.mask = LVCF_WIDTH;
            column.cx = Scale(260);
            ListView_InsertColumn(m_scenes, 0, &column);
            m_title = CreateControl(L"STATIC", L"", SS_LEFT);
            m_description = CreateControl(L"STATIC", L"", SS_LEFT);
            m_view = CreateControl(L"COMBOBOX", L"Camera", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, View);
            m_profile = CreateControl(L"COMBOBOX", L"Profile", WS_TABSTOP | CBS_DROPDOWNLIST, Profile);
            m_backend = CreateControl(L"COMBOBOX", L"Backend", WS_TABSTOP | CBS_DROPDOWNLIST, Backend);
            m_resolution = CreateControl(L"COMBOBOX", L"Resolution", WS_TABSTOP | CBS_DROPDOWNLIST, Resolution);
            if (m_developer)
            {
                m_routeLabel = CreateControl(L"STATIC", L"Pipeline / Submission", SS_LEFT);
                m_route = CreateControl(L"COMBOBOX", L"Pipeline / Submission",
                    WS_TABSTOP | CBS_DROPDOWNLIST, PipelineSubmission);
            }
            m_tour = CreateControl(L"BUTTON", L"Camera tour", WS_TABSTOP | BS_AUTOCHECKBOX, Tour);
            m_launch = CreateControl(L"BUTTON", L"Launch scene", WS_TABSTOP | BS_DEFPUSHBUTTON, Launch);
            m_openResults = CreateControl(L"BUTTON", L"Open results", WS_TABSTOP | BS_PUSHBUTTON, OpenResults);
            m_status = CreateControl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX);
            const std::array<const wchar_t*, 4> labels{L"Camera", L"Profile", L"Backend", L"Resolution"};
            for (size_t index = 0; index < labels.size(); ++index)
                m_labels[index] = CreateControl(L"STATIC", labels[index], SS_LEFT);
            AddChoice(m_backend, L"DirectX 12");
            AddChoice(m_backend, L"Vulkan");
            AddChoice(m_resolution, L"2560 × 1440");
            AddChoice(m_resolution, L"1920 × 1080");
            AddChoice(m_resolution, L"1280 × 720");
            for (HWND combo : {m_backend, m_resolution})
                SendMessageW(combo, CB_SETCURSEL, 0, 0);
            EnableWindow(m_openResults, FALSE);
            SetFonts();
            RefreshGroup();
            Layout();
        }

        static void AddChoice(HWND combo, const wchar_t* value)
        {
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(value));
        }

        void SetStatus(const std::wstring& value)
        {
            m_profileHint = false;
            if (m_status)
                SetWindowTextW(m_status, value.c_str());
        }

        void Layout()
        {
            if (!m_status)
                return;
            RECT client{};
            GetClientRect(m_window, &client);
            const int width = client.right;
            const int height = client.bottom;
            const int x = Scale(28);
            const int inset = Scale(22);
            const int side = Scale(252);
            const int left = x + side + inset;
            const int right = width - x;
            const int settingsWidth = Scale(224);
            const int settings = right - settingsWidth;
            const int bottom = height - Scale(40);
            const auto layout = SettingsFor(m_developer, m_showRoute);
            const int contentTop = Scale(layout.contentTop);
            const auto place = [](HWND control, int left, int top, int w, int h)
            {
                MoveWindow(control, left, top, (std::max)(w, 1), (std::max)(h, 1), TRUE);
            };
            if (m_tabs)
                place(m_tabs, x, Scale(89), width - 2 * x, Scale(33));
            place(m_scenes, x, contentTop, side, bottom - contentTop - inset);
            ListView_SetColumnWidth(m_scenes, 0, side - Scale(12));
            place(m_title, left, contentTop, settings - left - inset, Scale(35));

            const int previewWidth = settings - inset - left;
            const int previewTop = contentTop + Scale(51);
            const int available = bottom - Scale(94) - previewTop;
            const int previewHeight = (std::max)(1, (std::min)(previewWidth * 9 / 16, available));
            m_photo = {left, previewTop, left + (std::max)(previewWidth, 1), previewTop + previewHeight};
            place(m_description, left, m_photo.bottom + Scale(15), previewWidth, Scale(70));

            const std::array<HWND, 4> combos{m_view, m_profile, m_backend, m_resolution};
            int top = contentTop;
            for (size_t index = 0; index < combos.size(); ++index)
            {
                place(m_labels[index], settings, top, settingsWidth, Scale(19));
                place(combos[index], settings, top + Scale(22), settingsWidth, Scale(250));
                top += Scale(layout.rowPitch);
            }
            if (m_showRoute)
            {
                place(m_routeLabel, settings, top, settingsWidth, Scale(19));
                place(m_route, settings, top + Scale(22), settingsWidth, Scale(160));
                top += Scale(layout.rowPitch);
            }
            place(m_tour, settings, top + Scale(2), settingsWidth, Scale(22));
            place(m_launch, settings, top + Scale(43), settingsWidth, Scale(34));
            place(m_openResults, settings, top + Scale(88), settingsWidth, Scale(28));
            m_statusTop = bottom - Scale(1);
            place(m_status, x, bottom + Scale(6), width - 2 * x, Scale(29));
            InvalidateRect(m_window, nullptr, FALSE);
        }

        const SceneEntry* CurrentScene() const
        {
            if (m_activeScene >= m_entries.size())
                return nullptr;
            return &m_entries[m_activeScene];
        }

        HIMAGELIST CreateImageList()
        {
            const int width = Scale(87);
            const int height = Scale(50);
            HIMAGELIST images = ImageList_Create(width, height, ILC_COLOR32, 4, 4);
            if (!images)
                return nullptr;
            const HDC screen = GetDC(m_window);
            const HDC canvas = CreateCompatibleDC(screen);
            if (canvas)
            {
                for (const size_t entryIndex : m_visibleEntries)
                {
                    const auto& picture = m_previews[entryIndex];
                    const HBITMAP image = CreateCompatibleBitmap(screen, width, height);
                    if (!image)
                        break;
                    const auto original = SelectObject(canvas, image);
                    const RECT rect{0, 0, width, height};
                    FillRect(canvas, &rect, m_matte);
                    DrawPreview(canvas, rect, picture);
                    SelectObject(canvas, original);
                    ImageList_Add(images, image, nullptr);
                    DeleteObject(image);
                }
                DeleteDC(canvas);
            }
            ReleaseDC(m_window, screen);
            return images;
        }

        void RefreshGroup()
        {
            m_refreshing = true;
            ListView_DeleteAllItems(m_scenes);
            m_visibleEntries.clear();
            const auto group = m_tabs ? static_cast<Group>(TabCtrl_GetCurSel(m_tabs)) : Group::Showcase;
            for (size_t index = 0; index < m_entries.size(); ++index)
            {
                if (m_entries[index].group != group || !ShowGroup(group, m_developer))
                    continue;
                m_visibleEntries.push_back(index);
                if (!m_entries[index].preview.empty() && m_previews[index].pixels.empty())
                    m_previews[index] = ReadPreview(m_imageFactory.Get(), ResolvePreview(m_buildRoot, m_entries[index].preview));
            }
            const HIMAGELIST images = CreateImageList();
            ListView_SetImageList(m_scenes, images, LVSIL_SMALL);
            if (m_thumbnails)
                ImageList_Destroy(m_thumbnails);
            m_thumbnails = images;
            for (size_t row = 0; row < m_visibleEntries.size(); ++row)
            {
                auto& entry = m_entries[m_visibleEntries[row]];
                LVITEMW item{};
                item.mask = LVIF_TEXT | LVIF_IMAGE;
                item.iItem = static_cast<int>(row);
                item.iImage = images && row < static_cast<size_t>(ImageList_GetImageCount(images))
                    ? static_cast<int>(row) : I_IMAGENONE;
                item.pszText = entry.title.data();
                ListView_InsertItem(m_scenes, &item);
            }
            if (!m_visibleEntries.empty())
                ListView_SetItemState(m_scenes, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            m_refreshing = false;
            SelectScene();
        }

        void RefreshProfiles(const SceneEntry& scene, size_t route, bool changingScene)
        {
            const auto count = ProfileCount(scene, route);
            auto selected = SendMessageW(m_profile, CB_GETCURSEL, 0, 0);
            if (scene.group != Group::Showcase)
                selected = scene.group == Group::Validation || scene.id == L"room-gi" ? CB_ERR : 0;
            else if (static_cast<size_t>(selected) >= count)
                selected = changingScene ? 0 : CB_ERR;
            if (SendMessageW(m_profile, CB_GETCOUNT, 0, 0) != static_cast<LRESULT>(count))
            {
                SendMessageW(m_profile, CB_RESETCONTENT, 0, 0);
                for (size_t i = 0; i < count; ++i)
                {
                    if (SendMessageW(m_profile, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(Profiles[i].label)) != static_cast<LRESULT>(i))
                        throw std::runtime_error("Unable to populate the profile choices.");
                }
            }
            SendMessageW(m_profile, CB_SETCURSEL, static_cast<WPARAM>(selected), 0);
            EnableWindow(m_profile, scene.group == Group::Showcase);
            const bool sceneGI = static_cast<size_t>(selected) < count &&
                                 Profiles[static_cast<size_t>(selected)].sceneGI;
            SetWindowTextW(m_labels[1], sceneGI ? L"Profile (experimental RT)" : L"Profile");
            if (sceneGI && !m_process)
            {
                SetStatus(L"Scene GI requires hardware ray tracing. The four-scene 2K 60 FPS target is unmet.");
                m_profileHint = true;
            }
            else if (m_profileHint)
                SetStatus(L"");
        }

        void RefreshRoutes()
        {
            if (!m_route)
                return;
            const auto* scene = CurrentScene();
            const bool reset = SendMessageW(m_route, CB_GETCURSEL, 0, 0) > 0;
            const bool show = scene && ShowRouteControl(scene->group, m_developer);
            SendMessageW(m_route, CB_RESETCONTENT, 0, 0);
            if (show)
            {
                const auto profile = static_cast<size_t>(SendMessageW(m_profile, CB_GETCURSEL, 0, 0));
                const bool vulkan = SendMessageW(m_backend, CB_GETCURSEL, 0, 0) != 0;
                const auto count = RouteCount(*scene, m_developer, profile, vulkan);
                for (size_t i = 0; i < count; ++i)
                {
                    if (SendMessageW(m_route, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(Routes[i].label)) != static_cast<LRESULT>(i))
                        throw std::runtime_error("Unable to populate the pipeline and submission choices.");
                }
                SendMessageW(m_route, CB_SETCURSEL, 0, 0);
                EnableWindow(m_route, count > 1);
            }
            ShowWindow(m_routeLabel, show ? SW_SHOW : SW_HIDE);
            ShowWindow(m_route, show ? SW_SHOW : SW_HIDE);
            if (m_showRoute != show)
            {
                m_showRoute = show;
                Layout();
            }
            if (reset)
                SetStatus(L"Pipeline and submission selection cleared. The next launch defaults to Direct.");
        }

        void SelectScene()
        {
            const int row = ListView_GetNextItem(m_scenes, -1, LVNI_SELECTED);
            if (row < 0 || static_cast<size_t>(row) >= m_visibleEntries.size())
            {
                m_activeScene = (std::numeric_limits<size_t>::max)();
                SetWindowTextW(m_title, L"");
                SetWindowTextW(m_description, L"");
                RefreshRoutes();
                EnableWindow(m_launch, FALSE);
                return;
            }
            m_activeScene = m_visibleEntries[static_cast<size_t>(row)];
            const auto& entry = m_entries[m_activeScene];
            SetWindowTextW(m_title, entry.title.c_str());
            SetWindowTextW(m_description, entry.description.c_str());
            SendMessageW(m_view, CB_RESETCONTENT, 0, 0);
            for (const auto& view : entry.views)
                AddChoice(m_view, BookmarkLabel(view).c_str());
            SendMessageW(m_view, CB_SETCURSEL, 0, 0);
            SendMessageW(m_tour, BM_SETCHECK, BST_UNCHECKED, 0);
            const bool showcase = entry.group == Group::Showcase;
            const bool benchmark = entry.group == Group::Benchmark;
            EnableWindow(m_view, entry.views.size() > 1);
            RefreshProfiles(entry, 0, true);
            if (benchmark)
                SendMessageW(m_resolution, CB_SETCURSEL, 0, 0);
            EnableWindow(m_resolution, !benchmark);
            RefreshRoutes();
            ShowWindow(m_tour, showcase && entry.id != L"rainfall-gorge" ? SW_SHOW : SW_HIDE);
            EnableWindow(m_launch, !m_process);
            SetWindowTextW(m_launch, entry.group == Group::Benchmark ? L"Run benchmark" : L"Launch scene");
            InvalidateRect(m_window, &m_photo, FALSE);
        }

        FS::path ResolveHost(const SceneEntry& entry) const
        {
            const auto filename = entry.package.empty() ? L"RenderVerseSamples.exe" : L"RenderVerseSamplesCooked.exe";
            const auto sibling = m_samplesRoot / L"RenderVerseSamples";
            const auto configured = sibling / m_configuration / filename;
            if (ExistingFile(configured))
                return configured;
            return sibling / filename;
        }

        void StartScene()
        {
            const auto* entry = CurrentScene();
            if (m_process || !entry)
                return;
            const auto host = ResolveHost(*entry);
            if (!ExistingFile(host))
            {
                SetStatus(L"Scene host missing. Build " + host.filename().wstring() + L" in this configuration.");
                return;
            }
            const auto assetRoot = host.parent_path() / L"Assets" /
                (entry->package.empty() ? L"Samples" : entry->package.c_str());
            if (!ExistingFile(assetRoot / L"catalog.json") || !ExistingFile(assetRoot / L"renderverse-samples.json"))
            {
                SetStatus(L"Stage " + assetRoot.filename().wstring() + L" beside the scene host.");
                return;
            }
            const auto backend = SendMessageW(m_backend, CB_GETCURSEL, 0, 0);
            if (backend != 0 && backend != 1)
            {
                SetStatus(L"Choose DirectX 12 or Vulkan before launching.");
                return;
            }
            const bool vulkan = backend == 1;
            const auto shaderRoot = m_buildRoot / L"Tests" / L"Fixtures" / L"Gfx25CandidateShaders" /
                (vulkan ? L"Vulkan" : L"DX12");
            if (!entry->package.empty() && !ExistingDirectory(shaderRoot))
            {
                SetStatus(vulkan ? L"Cook the Vulkan shader catalog for this build." :
                    L"Cook the DX12 shader catalog for this build.");
                return;
            }
            const auto resolution = static_cast<size_t>(SendMessageW(m_resolution, CB_GETCURSEL, 0, 0));
            const std::array<unsigned int, 3> widths{2560, 1920, 1280};
            const std::array<unsigned int, 3> heights{1440, 1080, 720};
            const auto view = static_cast<size_t>(SendMessageW(m_view, CB_GETCURSEL, 0, 0));
            const auto selection = SendMessageW(m_profile, CB_GETCURSEL, 0, 0);
            const bool noProfile = entry->group == Group::Validation || entry->id == L"room-gi";
            const auto profile = noProfile && selection == CB_ERR ? 0u : static_cast<size_t>(selection);
            const bool tour = entry->group == Group::Showcase && entry->id != L"rainfall-gorge" &&
                SendMessageW(m_tour, BM_GETCHECK, 0, 0) == BST_CHECKED;

            if (resolution >= widths.size() || (!tour && view >= entry->views.size()))
            {
                SetStatus(L"Choose a camera and resolution before launching.");
                return;
            }
            const auto selectedRoute = ShowRouteControl(entry->group, m_developer)
                ? static_cast<size_t>(SendMessageW(m_route, CB_GETCURSEL, 0, 0)) : 0u;
            if (profile >= ProfileCount(*entry, selectedRoute))
            {
                SetStatus(L"Choose a valid profile. Scene GI requires a High showcase with Deferred / Direct.");
                return;
            }
            if (selectedRoute >= RouteCount(*entry, m_developer, profile, vulkan))
            {
                SetStatus(L"Choose a valid pipeline and submission path before launching.");
                return;
            }
            m_lastOutput = NewRunDirectory(m_buildRoot);
            EnableWindow(m_openResults, TRUE);
            const auto arguments = LaunchArguments(*entry, view, profile, tour, vulkan,
                widths[resolution], heights[resolution], shaderRoot, m_lastOutput, m_developer, selectedRoute);
            std::ofstream launch(m_lastOutput / L"command.txt", std::ios::binary);
            launch << ToUtf8(CommandLine(host, arguments)) << '\n';
            launch.close();
            if (!launch)
                throw std::runtime_error("Unable to save the launch arguments.");

            const bool benchmark = entry->group == Group::Benchmark;
            const auto& route = Routes.at(selectedRoute);
            if (benchmark)
            {
                m_lastBenchmark = {ToUtf8(entry->sample), vulkan ? "vulkan" : "dx12",
                    route.forwardPlus ? "forward-plus" : ToUtf8(entry->pipeline),
                    route.gpuDriven ? "gpu-driven" : "direct", ToUtf8(m_lastOutput.filename().native())};
            }
            m_process.value = LaunchHost(host, arguments, m_lastOutput, benchmark);
            EnableWindow(m_launch, FALSE);
            m_lastGroup = entry->group;
            m_lastGpuRequest = Routes.at(selectedRoute).gpuDriven ? entry->sample : std::wstring{};
            SetStatus(L"Running " + entry->title + L". Diagnostic output is available in Open results.");
            SetTimer(m_window, RVX_CHILD_TIMER, 200, nullptr);
        }

        void CheckChild()
        {
            if (!m_process || WaitForSingleObject(m_process.value, 0) != WAIT_OBJECT_0)
                return;
            DWORD exitCode = 1;
            const bool haveExitCode = GetExitCodeProcess(m_process.value, &exitCode) != FALSE;
            CloseHandle(m_process.Release());
            KillTimer(m_window, RVX_CHILD_TIMER);
            EnableWindow(m_launch, CurrentScene() != nullptr);
            if (!haveExitCode)
                SetStatus(L"Unable to confirm scene exit. Open results to inspect host.log.");
            else if (exitCode != 0)
                SetStatus(L"Scene exited with code " + std::to_wstring(exitCode) +
                    L". Open results to read host.log and the report.");
            else if (m_lastGroup == Group::Benchmark)
            {
                try
                {
                    SetStatus(BenchmarkSummary(m_lastBenchmark, LoadJson(m_lastOutput / L"sample.json"),
                        LoadJson(m_lastOutput / L"assessment.json"), LoadJson(m_lastOutput / L"benchmark-frames.json")));
                }
                catch (const std::exception& error)
                {
                    SetStatus(L"Invalid benchmark. " + Widen(error.what()) + L" Open results for details.");
                }
            }
            else if (!m_lastGpuRequest.empty())
            {
                const auto report = LoadJson(m_lastOutput / L"sample.json");
                if (report.at("pass") != true || report.at("sampleName") != ToUtf8(m_lastGpuRequest) ||
                    report.at("requestedRenderPath") != "gpu-driven" || report.at("actualRenderPath") != "gpu-driven")
                    SetStatus(L"GPU Driven execution was not confirmed. Open results to inspect the report and host log.");
                else
                    SetStatus(L"GPU Driven submission confirmed in the sample report. Open results for details.");
            }
            else
                SetStatus(L"Scene closed. Open results to inspect the report and host log.");
        }

        void Paint()
        {
            PAINTSTRUCT state{};
            const HDC dc = BeginPaint(m_window, &state);
            RECT client{};
            GetClientRect(m_window, &client);
            FillRect(dc, &state.rcPaint, m_paper);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, Ink);
            const auto prior = SelectObject(dc, m_brand);
            RECT brand{Scale(28), Scale(13), client.right - Scale(28), Scale(58)};
            DrawTextW(dc, L"RenderVerseX", -1, &brand, DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, m_body);
            SetTextColor(dc, Quiet);
            RECT label{Scale(30), Scale(61), client.right - Scale(28), Scale(83)};
            DrawTextW(dc, L"SCENE GALLERY", -1, &label, DT_SINGLELINE | DT_NOPREFIX);

            if (CurrentScene() && !IsRectEmpty(&m_photo))
            {
                FillRect(dc, &m_photo, m_matte);
                const auto& preview = m_previews[m_activeScene];
                if (!preview.pixels.empty())
                    DrawPreview(dc, m_photo, preview);
                else
                {
                    SetTextColor(dc, RGB(235, 234, 215));
                    RECT empty = m_photo;
                    DrawTextW(dc, L"No local capture", -1, &empty,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
            }
            RECT line{Scale(28), m_statusTop, client.right - Scale(28), m_statusTop + Scale(1)};
            FillRect(dc, &line, m_rule);
            SelectObject(dc, prior);
            EndPaint(m_window, &state);
        }

        LRESULT OnMessage(UINT message, WPARAM wParam, LPARAM lParam)
        {
            switch (message)
            {
                case WM_CREATE:
                    Initialize();
                    SetStatus(L"Choose a scene and camera. The default output is 2560 × 1440.");
                    return 0;
                case WM_GETMINMAXINFO:
                {
                    auto* limits = reinterpret_cast<MINMAXINFO*>(lParam);
                    limits->ptMinTrackSize = {Scale(1035), Scale(704)};
                    return 0;
                }
                case WM_DPICHANGED:
                {
                    m_dpi = HIWORD(wParam);
                    const auto* rc = reinterpret_cast<const RECT*>(lParam);
                    SetWindowPos(m_window, nullptr, rc->left, rc->top, rc->right - rc->left,
                        rc->bottom - rc->top, SWP_NOACTIVATE | SWP_NOZORDER);
                    SetFonts();
                    const auto current = CurrentScene();
                    const auto row = ListView_GetNextItem(m_scenes, -1, LVNI_SELECTED);
                    RefreshGroup();
                    if (current && row > 0)
                        ListView_SetItemState(m_scenes, row, LVIS_SELECTED | LVIS_FOCUSED,
                            LVIS_SELECTED | LVIS_FOCUSED);
                    Layout();
                    return 0;
                }
                case WM_SIZE:
                    Layout();
                    return 0;
                case WM_PAINT:
                    Paint();
                    return 0;
                case WM_ERASEBKGND:
                    return 1;
                case WM_CTLCOLORSTATIC:
                {
                    auto dc = reinterpret_cast<HDC>(wParam);
                    SetTextColor(dc, reinterpret_cast<HWND>(lParam) == m_title ? Ink : Quiet);
                    SetBkColor(dc, Paper);
                    return reinterpret_cast<LRESULT>(m_paper);
                }
                case WM_NOTIFY:
                {
                    const auto& notice = *reinterpret_cast<NMHDR*>(lParam);
                    if (notice.idFrom == Tabs && notice.code == TCN_SELCHANGE)
                        RefreshGroup();
                    if (!m_refreshing && notice.idFrom == Scenes && notice.code == LVN_ITEMCHANGED)
                    {
                        const auto& change = *reinterpret_cast<NMLISTVIEW*>(lParam);
                        if (((change.uOldState ^ change.uNewState) & LVIS_SELECTED) != 0)
                            SelectScene();
                    }
                    if (notice.idFrom == Scenes && (notice.code == NM_DBLCLK || notice.code == NM_RETURN))
                        StartScene();
                    return 0;
                }
                case WM_COMMAND:
                    if (HIWORD(wParam) == CBN_SELCHANGE && CurrentScene())
                    {
                        const auto& scene = *CurrentScene();
                        const auto route = ShowRouteControl(scene.group, m_developer)
                            ? static_cast<size_t>(SendMessageW(m_route, CB_GETCURSEL, 0, 0)) : 0u;
                        if (LOWORD(wParam) == PipelineSubmission)
                            RefreshProfiles(scene, route, false);
                        if (LOWORD(wParam) == Profile || LOWORD(wParam) == Backend)
                        {
                            const auto profile = static_cast<size_t>(SendMessageW(m_profile, CB_GETCURSEL, 0, 0));
                            if (scene.group == Group::Showcase && profile >= ProfileCount(scene, route))
                            {
                                SetStatus(L"Select Deferred / Direct before choosing Scene GI.");
                                return 0;
                            }
                            RefreshRoutes();
                            RefreshProfiles(scene, 0, false);
                        }
                    }
                    if (LOWORD(wParam) == Launch || LOWORD(wParam) == IDOK)
                        StartScene();
                    if (LOWORD(wParam) == Tour && CurrentScene() && CurrentScene()->group == Group::Showcase)
                        EnableWindow(m_view, SendMessageW(m_tour, BM_GETCHECK, 0, 0) == BST_UNCHECKED);
                    if (LOWORD(wParam) == OpenResults && !m_lastOutput.empty())
                    {
                        const auto result = ShellExecuteW(m_window, L"open", m_lastOutput.c_str(),
                            nullptr, nullptr, SW_SHOWNORMAL);
                        if (reinterpret_cast<INT_PTR>(result) <= 32)
                            SetStatus(L"Unable to open the results directory.");
                    }
                    return 0;
                case WM_TIMER:
                    if (wParam == RVX_CHILD_TIMER)
                        CheckChild();
                    return 0;
                case WM_DESTROY:
                    KillTimer(m_window, RVX_CHILD_TIMER);
                    PostQuitMessage(0);
                    return 0;
                default:
                    return DefWindowProcW(m_window, message, wParam, lParam);
            }
        }

        FS::path m_directory;
        FS::path m_samplesRoot;
        FS::path m_buildRoot;
        FS::path m_configuration;
        FS::path m_lastOutput;
        std::vector<SceneEntry> m_entries;
        std::vector<Bitmap> m_previews;
        std::vector<size_t> m_visibleEntries;
        size_t m_activeScene = (std::numeric_limits<size_t>::max)();
        Group m_lastGroup = Group::Showcase;
        BenchmarkRequest m_lastBenchmark;
        std::wstring m_lastGpuRequest;
        bool m_showRoute = false;
        bool m_developer = false;
        bool m_refreshing = false;
        UINT m_dpi = 96;
        int m_statusTop = 0;
        RECT m_photo{};
        Handle m_process;
        ComPtr<IWICImagingFactory> m_imageFactory;
        HIMAGELIST m_thumbnails = nullptr;
        HBRUSH m_paper;
        HBRUSH m_matte;
        HBRUSH m_rule;
        HFONT m_heading = nullptr;
        HFONT m_brand = nullptr;
        HFONT m_body = nullptr;
        HWND m_window = nullptr;
        HWND m_tabs = nullptr;
        HWND m_scenes = nullptr;
        HWND m_title = nullptr;
        HWND m_description = nullptr;
        HWND m_view = nullptr;
        HWND m_profile = nullptr;
        bool m_profileHint = false;
        HWND m_backend = nullptr;
        HWND m_resolution = nullptr;
        HWND m_routeLabel = nullptr;
        HWND m_route = nullptr;
        HWND m_tour = nullptr;
        HWND m_launch = nullptr;
        HWND m_openResults = nullptr;
        HWND m_status = nullptr;
        std::array<HWND, 4> m_labels{};
    };

    void Require(bool condition)
    {
        if (!condition)
            throw std::runtime_error("Showcase launcher self-test failed.");
    }

    void CheckBenchmarkSummary()
    {
        for (const bool indirect : {false, true})
        {
            const BenchmarkRequest request{"bistro-showcase", "dx12", "forward-plus",
                indirect ? "gpu-driven" : "direct", "launcher-test"};
            const std::string tier = indirect ? "GPUResidentScene" : "Direct";
            const auto batches = indirect ? 2u : 0u;
            const auto direct = indirect ? 0u : 4u;
            const auto sources = indirect ? 5u : 0u;
            const Json diagnostics{
                {"renderPolicyExecutedTier", tier}, {"renderPolicySelectedTier", tier},
                {"renderPolicyTierFallbackReason", "None"}, {"opaqueExecutionCompleted", true},
                {"gpuDrivenRequestedMode", indirect ? "ForceEnabled" : "ForceDisabled"},
                {"gpuDrivenEnabled", indirect}, {"gpuDrivenOpaqueIndirectSubmitted", indirect},
                {"gpuDrivenOpaqueIndirectEligible", indirect}, {"gpuDrivenOpaqueIndirectRequested", indirect},
                {"gpuDrivenGraphPassAdded", indirect}, {"gpuDrivenGraphPassRecorded", indirect},
                {"gpuDrivenExecutionRecorded", indirect}, {"gpuDrivenOpaqueIndirectBatchCount", batches},
                {"gpuDrivenOpaqueIndirectDrawUpperBound", batches}, {"gpuDrivenOpaqueDirectDrawCount", direct},
                {"gpuDrivenOpaqueSubmittedSourcePacketCount", sources}, {"opaqueExecutedDrawCount", direct},
                {"opaqueExecutedDrawCountAvailable", !indirect}};
            Json sample{
                {"schemaId", "RVX.SampleReport"}, {"pass", true}, {"sampleName", request.sample},
                {"readiness", {{"ready", true}}}, {"assessment", {{"pass", true}}},
                {"validationRunId", request.runId}, {"requestedBackend", "dx12"}, {"backend", "dx12"},
                {"showcaseProfile", "realtime"}, {"quality", "high"}, {"width", 2560}, {"height", 1440},
                {"requestedRenderPath", request.path}, {"actualRenderPath", request.path},
                {"fallbackReasons", Json::array()}, {"presentedFrameSequence", 400u}, {"renderDiagnostics", diagnostics}};
            const Json fingerprint{
                {"sampleId", request.sample}, {"backend", request.backend},
                {"renderConfiguration", "forward-plus|" + request.path +
                    "|high|2560x1440|view=hero|validation=off|assessment-profile=benchmark"}};
            const Json assessment{{"schema", "RVX.FrameworkAssessmentReport"}, {"schemaVersion", 2},
                {"blocked", false}, {"metadata", {{"fingerprint", fingerprint}}}};
            Json series{{"schema", "RVX.SampleBenchmarkFrameSeries"}, {"schemaVersion", 1},
                {"runId", request.runId}, {"sample", request.sample}, {"view", "hero"},
                {"renderPath", request.path}, {"showcaseProfile", "realtime"}, {"surfaceGeneration", 1u},
                {"warmupFrames", 60}, {"requestedMeasuredFrames", 300}, {"cpuSampleCount", 300},
                {"gpuSampleCount", 300}, {"presentIntervalClock", "render-steady-clock-present-return"},
                {"rows", Json::array()}};
            auto& rows = series.at("rows");
            for (unsigned int i = 0; i < 300; ++i)
            {
                const auto ms = i < 285 ? 3u : 4u;
                rows.push_back({
                    {"tick", 61u + i}, {"sourceFrameSequence", 101u + i},
                    {"presentIntervalNs", i % 2 ? 10000000u : 30000000u}, {"cpuNs", {{"accepted", 8000000u}}},
                    {"submission", {{"selectedTier", tier}, {"executedTier", tier}, {"tierFallbackReason", "None"},
                        {"directOpaqueDraws", direct}, {"indirectOpaqueBatches", batches}, {"indirectSourcePackets", sources}}},
                    {"work", {{"opaqueDraws", indirect ? Json(nullptr) : Json(direct)}}},
                    {"gpu", {{"timestampFrequency", 1000000u}, {"timestampValidBits", 64u},
                        {"startTimestamp", 10000u * i + 1u}, {"endTimestamp", 10000u * i + 1u + ms * 1000u},
                        {"completionValue", i + 1u}, {"elapsedTimestampTicks", ms * 1000u}, {"terminalCriticalPathMs", ms}}}});
            }
            const auto summarize = [&] { return BenchmarkSummary(request, sample, assessment, series); };
            Require(summarize() == L"300 frames    50.0 FPS    Present P95 30.00 ms    Render CPU avg 8.00 ms    GPU terminal P95 3.00 ms");
            const auto reject = [&](Json& field, Json bad)
            {
                field.swap(bad);
                bool rejected = false;
                try { static_cast<void>(summarize()); }
                catch (const std::runtime_error&) { rejected = true; }
                field.swap(bad);
                Require(rejected);
            };
            reject(series.at("runId"), "another-run");
            reject(series.at("sample"), "another-sample");
            reject(series.at("gpuSampleCount"), 299u);
            reject(rows[1]["gpu"], nullptr);
            reject(rows[1]["gpu"]["completionValue"], 1u);
            reject(rows[1]["gpu"]["elapsedTimestampTicks"], 1u);
            reject(rows[1]["gpu"]["startTimestamp"], 16000u);
            reject(rows[1]["gpu"]["endTimestamp"], 13000u);
            reject(sample["presentedFrameSequence"], 401u);
            reject(rows[1]["presentIntervalNs"], 0u);
            reject(rows[1]["cpuNs"]["accepted"], 0u);
            reject(rows[1]["sourceFrameSequence"], 103u);
            reject(rows[1]["submission"]["tierFallbackReason"], "Unavailable");
            reject(rows[1]["submission"]["executedTier"], indirect ? "Direct" : "IndirectGrouped");
            reject(rows[1]["submission"]["directOpaqueDraws"], 1u);
            reject(sample.at("pass"), false);
            reject(sample.at("actualRenderPath"), indirect ? "direct" : "gpu-driven");
        }
    }

    void SelfTest(const std::vector<SceneEntry>& entries)
    {
        CheckBenchmarkSummary();
        const std::set<std::wstring> expected{
            L"bistro-showcase", L"authored-living-room", L"roadside-station", L"rainfall-gorge"
        };
        const std::set<std::wstring> expectedValidation{
            L"render-quality-lab", L"scene-lifecycle", L"physics-sandbox", L"animation-character"
        };
        std::set<std::wstring> actual;
        std::set<std::wstring> validation;
        std::set<std::wstring> benchmarks;
        std::set<std::wstring> labs;
        const auto hasValue = [](const std::vector<std::wstring>& args,
                                 std::wstring_view option, std::wstring_view value)
        {
            const auto found = std::find(args.begin(), args.end(), option);
            return found != args.end() && std::next(found) != args.end() &&
                *std::next(found) == value && std::count(args.begin(), args.end(), option) == 1;
        };
        // Test the same DIP spacing as Layout, reserving 64 DIP for window chrome
        // and 40 DIP for the status line at the minimum 704-DIP outer height.
        for (const bool developer : {false, true})
        {
            for (const auto group : {Group::Showcase, Group::Lab, Group::Benchmark, Group::Validation})
            {
                const bool show = ShowRouteControl(group, developer);
                Require(show == (developer && (group == Group::Showcase || group == Group::Benchmark)));
                const auto layout = SettingsFor(developer, show);
                Require(layout.rowCount == (show ? 5 : 4));
                Require(layout.rowPitch >= 22 + 30);
                const int actions = layout.contentTop + layout.rowPitch * layout.rowCount;
                Require(actions + 88 + 28 < 704 - 64 - 40);
            }
        }

        for (const auto& entry : entries)
        {
            const auto direct = LaunchArguments(entry, 0, 0, false, false, 2560, 1440,
                L"C:\\Local shaders\\DX12", L"C:\\Test directory");
            Require(hasValue(direct, L"--sample", entry.sample) &&
                    hasValue(direct, L"--pipeline", entry.pipeline) &&
                    hasValue(direct, L"--quality", entry.quality) &&
                    hasValue(direct, L"--render-path", L"direct") &&
                    hasValue(direct, L"--view", entry.views.front()));
            for (const bool developer : {false, true})
            for (const bool cinematic : {false, true})
            for (const bool vulkan : {false, true})
            {
                const bool comparison = developer && !cinematic && !vulkan &&
                    (entry.group == Group::Showcase || entry.group == Group::Benchmark);
                size_t allowed = 1;
                if (comparison && entry.sample != L"rainfall-gorge")
                    allowed = 4;
                Require(RouteCount(entry, developer, cinematic ? 1u : 0u, vulkan) == allowed);
                for (size_t index = 0; index <= Routes.size(); ++index)
                {
                    const auto launch = [&]
                    {
                        return LaunchArguments(entry, 0, cinematic ? 1u : 0u, false, vulkan, 2560, 1440,
                            L"shaders", L"results", developer, index);
                    };
                    if (index >= allowed)
                    {
                        bool rejected = false;
                        try
                        {
                            static_cast<void>(launch());
                        }
                        catch (const std::invalid_argument&)
                        {
                            rejected = true;
                        }
                        Require(rejected);
                        continue;
                    }
                    const auto args = launch();
                    std::set<std::wstring> flags;
                    for (const auto& argument : args)
                        if (argument.starts_with(L"--"))
                            Require(flags.insert(argument).second);
                    Require(!flags.contains(L"--scene-gi") && !flags.contains(L"--scene-gi-samples"));
                    Require(hasValue(args, L"--sample", entry.sample) &&
                            hasValue(args, L"--quality", entry.quality) &&
                            hasValue(args, L"--view", entry.views.front()) &&
                            hasValue(args, L"--backend", vulkan ? L"vulkan" : L"dx12") &&
                            hasValue(args, L"--pipeline", index >= 2 ? L"forward-plus" : entry.pipeline) &&
                            hasValue(args, L"--render-path", index % 2 ? L"gpu-driven" : L"direct"));
                    if (entry.group == Group::Showcase)
                        Require(hasValue(args, L"--showcase-profile", cinematic ? L"cinematic" : L"realtime"));
                    if (entry.group == Group::Benchmark)
                        Require(hasValue(args, L"--showcase-profile", L"realtime") &&
                                hasValue(args, L"--view", L"hero") && hasValue(args, L"--frames", L"300") &&
                                hasValue(args, L"--width", L"2560") && hasValue(args, L"--height", L"1440") &&
                                hasValue(args, L"--assessment-profile", L"benchmark") &&
                                flags.contains(L"--benchmark-frame-series") && !flags.contains(L"--showcase-tour"));
                }
            }
            // Profile selection and command generation must independently refuse
            // stale indices, aliases and incompatible developer submissions.
            const auto rejectProfile = [](const SceneEntry& candidate, size_t profile, size_t route,
                                          bool tour = false, bool vulkan = false, bool developer = true)
            {
                try
                {
                    static_cast<void>(LaunchArguments(candidate, 0, profile, tour, vulkan, 2560, 1440,
                        L"shaders", L"results", developer, route));
                }
                catch (const std::invalid_argument&)
                {
                    return;
                }
                Require(false);
            };
            rejectProfile(entry, Profiles.size(), 0);
            rejectProfile(entry, (std::numeric_limits<size_t>::max)(), 0);
            const bool publicScene = entry.group == Group::Showcase && expected.contains(entry.id);
            Require(ProfileCount(entry, 0) == (publicScene ? Profiles.size() : 2u));
            for (size_t profile = 2; profile < Profiles.size(); ++profile)
            {
                if (!publicScene)
                {
                    rejectProfile(entry, profile, 0);
                    continue;
                }
                rejectProfile(entry, profile, (std::numeric_limits<size_t>::max)());
                for (size_t route = 1; route <= Routes.size(); ++route)
                {
                    Require(ProfileCount(entry, route) == 2);
                    rejectProfile(entry, profile, route);
                }
                for (const bool developer : {false, true})
                for (const bool vulkan : {false, true})
                for (const bool tour : {false, true})
                {
                    if (tour && entry.id == L"rainfall-gorge")
                    {
                        rejectProfile(entry, profile, 0, tour, vulkan, developer);
                        continue;
                    }
                    Require(RouteCount(entry, developer, profile, vulkan) == 1);
                    const auto args = LaunchArguments(entry, 0, profile, tour, vulkan, 2560, 1440,
                        L"shaders", L"results", developer);
                    const bool lit = profile == 3;
                    auto original = LaunchArguments(entry, 0, lit ? 1u : 0u, tour, vulkan, 2560, 1440,
                        L"shaders", L"results", developer);
                    original.insert(original.end(), {L"--scene-gi", lit ? L"lit" : L"diffuse",
                                                      L"--scene-gi-samples", lit ? L"2" : L"1"});
                    Require(args == original && hasValue(args, L"--sample", entry.id) &&
                        hasValue(args, L"--showcase-profile", lit ? L"cinematic" : L"realtime") &&
                        hasValue(args, L"--backend", vulkan ? L"vulkan" : L"dx12") &&
                        hasValue(args, L"--scene-gi", lit ? L"lit" : L"diffuse") &&
                        hasValue(args, L"--scene-gi-samples", lit ? L"2" : L"1") &&
                        hasValue(args, L"--pipeline", L"deferred") && hasValue(args, L"--quality", L"high") &&
                        hasValue(args, L"--render-path", L"direct"));
                    for (const auto& arg : args)
                        Require(!arg.starts_with(L"--scene-gi-") || arg == L"--scene-gi-samples");
                    for (const auto* flag : {L"--room-gi", L"--frames", L"--smoke", L"--wait-ready",
                                             L"--assessment-profile", L"--benchmark-frame-series", L"--screenshot"})
                        Require(std::find(args.begin(), args.end(), flag) == args.end());
                }
                auto invalid = entry;
                invalid.quality = L"medium";
                rejectProfile(invalid, profile, 0);
                invalid = entry;
                invalid.pipeline = L"forward-plus";
                rejectProfile(invalid, profile, 0);
                invalid = entry;
                invalid.id = L"alias";
                rejectProfile(invalid, profile, 0);
                invalid.sample = invalid.id;
                rejectProfile(invalid, profile, 0);
                invalid = entry;
                invalid.package.clear();
                rejectProfile(invalid, profile, 0);
            }
            Require(ShowGroup(entry.group, true));
            Require(ShowGroup(entry.group, false) == (entry.group == Group::Showcase));
            if (entry.group == Group::Validation)
            {
                validation.insert(entry.id);
                Require(entry.sample == entry.id && entry.views.front() == L"hero");
                Require(std::find(direct.begin(), direct.end(), L"--benchmark-frame-series") == direct.end());
            }
            const bool roomGI = entry.id == L"room-gi";
            Require((std::find(direct.begin(), direct.end(), L"--room-gi") != direct.end()) == roomGI);
            if (roomGI)
            {
                Require(entry.group == Group::Lab && entry.sample == L"authored-living-room" &&
                        hasValue(direct, L"--room-exposure-ev100", L"1") &&
                        hasValue(direct, L"--room-gi-seed", L"2603"));
            }
            if (entry.group == Group::Showcase)
            {
                actual.insert(entry.id);
                Require(entry.quality == L"high" && entry.pipeline == L"deferred" &&
                        hasValue(direct, L"--showcase-profile", L"realtime"));
                Require(entry.views.front() == L"hero" && IsPreviewPath(entry.preview));
                const auto args = LaunchArguments(entry, 0, 1, false, true, 2560, 1440,
                    L"C:\\Local shaders\\Vulkan", L"C:\\Test directory");
                for (const auto* value : {L"--showcase-profile", L"cinematic", L"--view", L"hero",
                        L"--backend", L"vulkan", L"2560", L"1440"})
                    Require(std::find(args.begin(), args.end(), value) != args.end());
                if (entry.id != L"rainfall-gorge")
                {
                    const auto tour = LaunchArguments(entry, 0, 0, true, false, 2560, 1440,
                        L"C:\\Local shaders\\DX12", L"C:\\Test directory");
                    Require(std::find(tour.begin(), tour.end(), L"--showcase-tour") != tour.end());
                    Require(std::find(tour.begin(), tour.end(), L"--view") == tour.end());
                }
            }
            else
            {
                const bool usesRealtime = entry.group != Group::Validation && !roomGI;
                Require(usesRealtime ? hasValue(direct, L"--showcase-profile", L"realtime") :
                    std::find(direct.begin(), direct.end(), L"--showcase-profile") == direct.end());
                Require((std::find(direct.begin(), direct.end(), L"--cooked-shader-root") != direct.end()) ==
                        !entry.package.empty());
                if (entry.group == Group::Lab || entry.group == Group::Benchmark)
                {
                    Require(expected.contains(entry.sample) && entry.id != entry.sample &&
                            !entry.package.empty() && IsPreviewPath(entry.preview));
                    Require(hasValue(direct, L"--cooked-shader-root", L"C:\\Local shaders\\DX12"));
                }
                if (entry.group == Group::Lab)
                {
                    labs.insert(entry.sample);
                    Require(std::find(direct.begin(), direct.end(), L"--benchmark-frame-series") == direct.end());
                }
                if (entry.group == Group::Benchmark)
                {
                    Require(benchmarks.insert(entry.sample).second);
                    // An earlier UI selection must not change the fixed benchmark contract.
                    const auto run = LaunchArguments(entry, 0, 1, true, false, 1280, 720,
                        L"C:\\Local shaders\\DX12", L"C:\\Test directory");
                    Require(run == direct && hasValue(run, L"--view", L"hero") &&
                            hasValue(run, L"--width", L"2560") && hasValue(run, L"--height", L"1440") &&
                            hasValue(run, L"--frames", L"300") && hasValue(run, L"--ready-max-frames", L"2400") &&
                            hasValue(run, L"--assessment-profile", L"benchmark") &&
                            hasValue(run, L"--benchmark-frame-series", L"C:\\Test directory\\benchmark-frames.json") &&
                            hasValue(run, L"--assessment-report", L"C:\\Test directory\\assessment.json"));
                    for (const auto* flag : {L"--smoke", L"--wait-ready", L"--no-validation"})
                        Require(std::find(run.begin(), run.end(), flag) != run.end());
                    for (const auto* flag : {L"--showcase-tour", L"--room-gi", L"--screenshot", L"--workload-scale"})
                        Require(std::find(run.begin(), run.end(), flag) == run.end());
                }
            }
        }
        Require(actual == expected && benchmarks == expected && labs == expected && validation == expectedValidation &&
                !IsPreviewPath(L"../escape.png") && !IsPreviewPath(L"C:/escape.png"));

        const FS::path host = L"C:\\Program Files\\RVX\\RenderVerseSamples.exe";
        const std::vector<std::wstring> args{L"", L"alpha beta", L"quote\"", L"trailing\\", L"内景"};
        int count = 0;
        auto decoded = CommandLineToArgvW(CommandLine(host, args).c_str(), &count);
        bool same = decoded && count == static_cast<int>(args.size() + 1);
        if (same)
        {
            same = host.native() == decoded[0] && std::equal(args.begin(), args.end(), decoded + 1);
        }
        if (decoded)
            LocalFree(decoded);
        Require(same);
    }

    int Run(HINSTANCE instance, int showCommand, std::vector<SceneEntry> catalog,
        const FS::path& directory, bool developer)
    {
        const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        struct Apartment
        {
            HRESULT result;
            ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
        } cleanup{apartment};
        ComPtr<IWICImagingFactory> factory;
        if (SUCCEEDED(apartment))
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        ShowcaseWindow launcher(directory, std::move(catalog), developer, factory.Get());

        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        INITCOMMONCONTROLSEX controls{sizeof(INITCOMMONCONTROLSEX), ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES};
        InitCommonControlsEx(&controls);
        constexpr const wchar_t* ClassName = L"RVXShowcaseLauncherWindow";
        WNDCLASSW windowClass{};
        windowClass.lpfnWndProc = ShowcaseWindow::Dispatch;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = ClassName;
        if (!RegisterClassW(&windowClass))
            throw std::runtime_error("Unable to register the launcher window.");
        RECT area{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
        const int width = std::min<int>(MulDiv(1220, GetDpiForSystem(), 96), area.right - area.left);
        const int height = std::min<int>(MulDiv(758, GetDpiForSystem(), 96), area.bottom - area.top);
        const HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, ClassName, L"RenderVerseX Scene Gallery",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, width, height,
            nullptr, nullptr, instance, &launcher);
        if (!window)
            throw std::runtime_error("Unable to create the launcher window.");
        ShowWindow(window, showCommand);
        MSG message{};
        BOOL result = 0;
        while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0)
        {
            if (!IsDialogMessageW(window, &message))
            {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        return result < 0 ? 1 : static_cast<int>(message.wParam);
    }
}
} // namespace RVX

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int showCommand)
{
    int count = 0;
    auto* values = CommandLineToArgvW(GetCommandLineW(), &count);
    bool selfTest = false;
    bool developer = false;
    bool valid = values != nullptr;
    for (int index = 1; index < count; ++index)
    {
        const std::wstring_view argument(values[index]);
        if (argument == L"--self-test") selfTest = true;
        else if (argument == L"--developer") developer = true;
        else valid = false;
    }
    if (values)
        LocalFree(values);
    if (!valid)
    {
        if (!selfTest)
            MessageBoxW(nullptr, L"Use --developer for Rendering Lab, Benchmark and Validation, or --self-test to verify launch settings.",
                L"RenderVerseX", MB_OK | MB_ICONINFORMATION);
        return 2;
    }

    try
    {
        const auto directory = RVX::ExecutablePath().parent_path();
        auto entries = RVX::LoadCatalog(directory / L"ShowcaseCatalog.json");
        if (selfTest)
        {
            RVX::SelfTest(entries);
            return 0;
        }
        return RVX::Run(instance, showCommand, std::move(entries), directory, developer);
    }
    catch (const std::exception& error)
    {
        if (selfTest)
        {
            const auto message = RVX::Widen(error.what()) + L"\n";
            OutputDebugStringW(message.c_str());
        }
        else
        {
            const auto message = L"Unable to open the scene gallery. Check ShowcaseCatalog.json beside the launcher.\n" +
                RVX::Widen(error.what());
            MessageBoxW(nullptr, message.c_str(), L"RenderVerseX", MB_OK | MB_ICONERROR);
        }
        return 1;
    }
}
