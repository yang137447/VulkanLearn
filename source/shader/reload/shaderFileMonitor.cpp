#include "shader/reload/shaderFileMonitor.h"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "shader/build/contentHash.h"

namespace VL
{
namespace
{

bool IsGenerateOrSpvDirectory(const std::filesystem::path& component)
{
    return component == "generate" || component == "spv";
}

} // namespace

bool ShaderFileMonitor::IsTemporaryFileName(
    const std::filesystem::path& fileName)
{
    const std::string name = fileName.string();
    if (name.empty())
    {
        return false;
    }
    if (name.front() == '.' || name.front() == '~' || name.back() == '~')
    {
        return true;
    }
    static constexpr const char* TemporaryExtensions[] = {
        ".tmp", ".swp", ".swo", ".bak", ".old"};
    for (const char* extension : TemporaryExtensions)
    {
        if (name.size() >= std::char_traits<char>::length(extension) &&
            name.compare(
                name.size() - std::char_traits<char>::length(extension),
                std::char_traits<char>::length(extension),
                extension) == 0)
        {
            return true;
        }
    }
    return false;
}

bool ShaderFileMonitor::IsSourceOfTruthPath(
    const std::filesystem::path& relativePath)
{
    if (relativePath.empty() || relativePath.is_absolute())
    {
        return false;
    }
    for (const std::filesystem::path& component : relativePath)
    {
        if (IsGenerateOrSpvDirectory(component))
        {
            return false;
        }
    }
    if (IsTemporaryFileName(relativePath.filename()))
    {
        return false;
    }

    const std::string extension = relativePath.extension().string();
    if (extension == ".vert" || extension == ".frag" ||
        extension == ".comp" || extension == ".glsl")
    {
        return true;
    }

    const std::string fileName = relativePath.filename().string();
    if (extension == ".json" &&
        fileName.rfind("M_", 0) == 0)
    {
        return true;
    }
    return false;
}

void ShaderFileMonitor::Initialize(
    const std::filesystem::path& shaderRoot,
    std::chrono::milliseconds interval,
    size_t stablePolls)
{
    glslRoot = std::filesystem::weakly_canonical(
        shaderRoot / "glsl");
    if (!std::filesystem::is_directory(glslRoot))
    {
        throw std::runtime_error(
            "Shader GLSL root does not exist for file monitoring: " +
            glslRoot.string());
    }
    pollInterval = interval;
    requiredStablePolls = stablePolls == 0 ? 1 : stablePolls;
    sources.clear();
    lastScanTime = {};
    scanCount = 0;
    hashCount = 0;
    testScanSuspended = false;
    baselineSeeded = false;
    initialized = true;
}

std::optional<ShaderFileMonitor::ChangeBatch> ShaderFileMonitor::Poll()
{
    if (!initialized)
    {
        return std::nullopt;
    }
    static const bool diagnosticScanOff = [] {
        const char* value = std::getenv("VL_SHADER_FILE_SCAN_OFF");
        const bool disabled = value && std::string_view(value) == "1";
        if (disabled)
            std::cout << "[ShaderFileMonitor] periodic source scan disabled for profiling\n";
        return disabled;
    }();
    if (diagnosticScanOff)
        return std::nullopt;

    const auto now = std::chrono::steady_clock::now();
    if (testScanSuspended)
    {
        return std::nullopt;
    }
    if (now - lastScanTime < pollInterval)
    {
        return std::nullopt;
    }
    lastScanTime = now;

    std::map<std::string, TrackedSource> scannedSources;
    ++scanCount;
    ScanSources(scannedSources);

    ChangeBatch batch;
    const bool firstScan = !baselineSeeded;
    size_t newSourceIndex = 0;
    for (auto& [identity, next] : scannedSources)
    {
        const auto existingIt = sources.find(identity);
        if (existingIt == sources.end())
        {
            // New source discovered after the initial seed. Its digest must be
            // stable for the configured number of polls before it is reported.
            next.baselineDigest = HashSourceOrDefer(next.absolutePath);
            // 未变文件的 BLAKE3 复核分摊到四轮，避免每秒集中读完所有文件阻塞 GT。
            // 每项保存自己的截止轮次，目录增删不会让已有项被不断推迟。
            next.nextFullHashScan = scanCount + 1 + newSourceIndex++ % fullHashEveryNPolls;
            if (firstScan)
            {
                continue;
            }
            next.candidateDigest = next.baselineDigest;
            next.stablePollCount = 1;
            batch.observedSources.push_back(identity);
            if (next.stablePollCount >= requiredStablePolls)
            {
                next.stablePollCount = 0;
                batch.changedSources.push_back(identity);
            }
            continue;
        }

        const TrackedSource& previous = existingIt->second;
        // 时间戳和大小仅作快速筛选；限期复核内容，捕获恢复时间戳的等长修改。
        if (scanCount < previous.nextFullHashScan &&
            next.size == previous.size &&
            next.lastWriteTime == previous.lastWriteTime &&
            !previous.baselineDigest.empty() &&
            previous.stablePollCount == 0)
        {
            // mtime/size fast path. Any candidate that does pass the gate is
            // still confirmed by its BLAKE3-256 digest below.
            next = previous;
            continue;
        }

        next.baselineDigest = previous.baselineDigest;
        next.candidateDigest = previous.candidateDigest;
        next.stablePollCount = previous.stablePollCount;
        next.nextFullHashScan = previous.nextFullHashScan;

        const std::string currentDigest =
            HashSourceOrDefer(next.absolutePath);
        if (currentDigest.empty())
        {
            // Transiently unreadable (still being written). Defer without
            // committing a half-written state and retry next poll.
            next.stablePollCount = 0;
            next.nextFullHashScan = scanCount;
            continue;
        }
        next.nextFullHashScan = scanCount + fullHashEveryNPolls;
        if (currentDigest == previous.baselineDigest)
        {
            // Content is unchanged or settled back to the baseline.
            if (previous.stablePollCount > 0)
            {
                batch.observedSources.push_back(identity);
            }
            next.candidateDigest.clear();
            next.stablePollCount = 0;
            continue;
        }

        if (currentDigest == previous.candidateDigest &&
            previous.stablePollCount > 0)
        {
            next.stablePollCount = previous.stablePollCount + 1;
        }
        else
        {
            next.candidateDigest = currentDigest;
            next.stablePollCount = 1;
            batch.observedSources.push_back(identity);
        }

        if (next.stablePollCount >= requiredStablePolls)
        {
            next.baselineDigest = currentDigest;
            next.candidateDigest.clear();
            next.stablePollCount = 0;
            batch.changedSources.push_back(identity);
        }
    }

    // Deleted or renamed-away sources get an explicit debounced event.
    for (const auto& [identity, previous] : sources)
    {
        if (scannedSources.count(identity) != 0)
        {
            continue;
        }

        TrackedSource& missing = scannedSources[identity];
        missing = previous;
        missing.exists = false;
        missing.size = 0;
        missing.lastWriteTime.reset();
        if (missing.baselineDigest.empty())
        {
            // Already confirmed missing; keep the entry for rename-back.
            continue;
        }

        if (missing.candidateDigest.empty() && missing.stablePollCount > 0)
        {
            ++missing.stablePollCount;
        }
        else
        {
            missing.candidateDigest.clear();
            missing.stablePollCount = 1;
            batch.observedSources.push_back(identity);
        }

        if (missing.stablePollCount >= requiredStablePolls)
        {
            missing.baselineDigest.clear();
            missing.stablePollCount = 0;
            batch.changedSources.push_back(identity);
        }
    }

    sources = std::move(scannedSources);
    baselineSeeded = true;
    std::sort(
        batch.observedSources.begin(),
        batch.observedSources.end());
    batch.observedSources.erase(
        std::unique(
            batch.observedSources.begin(),
            batch.observedSources.end()),
        batch.observedSources.end());
    std::sort(
        batch.changedSources.begin(),
        batch.changedSources.end());
    batch.changedSources.erase(
        std::unique(
            batch.changedSources.begin(),
            batch.changedSources.end()),
        batch.changedSources.end());
    return batch.observedSources.empty() &&
            batch.changedSources.empty()
        ? std::nullopt
        : std::optional<ChangeBatch>(std::move(batch));
}

void ShaderFileMonitor::RefreshBaselineForSources(
    const std::vector<std::string>& normalizedSources)
{
    if (!initialized)
    {
        return;
    }
    for (const std::string& identity : normalizedSources)
    {
        auto sourceIt = sources.find(identity);
        if (sourceIt == sources.end())
        {
            continue;
        }
        TrackedSource& source = sourceIt->second;
        if (!source.exists)
        {
            continue;
        }
        try
        {
            source.baselineDigest =
                ContentHasher::HashFile(source.absolutePath).ToHex();
            source.candidateDigest = source.baselineDigest;
            source.stablePollCount = 0;
        }
        catch (const std::exception&)
        {
            // Leave the old baseline; the next poll retries the hash.
        }
    }
}

size_t ShaderFileMonitor::GetTrackedSourceCount() const
{
    return sources.size();
}

bool ShaderFileMonitor::HasUnstableSourceChanges() const
{
    for (const auto& [identity, source] : sources)
    {
        (void)identity;
        if (source.stablePollCount > 0)
        {
            return true;
        }
    }
    return false;
}

void ShaderFileMonitor::ScanSources(
    std::map<std::string, TrackedSource>& scannedSources) const
{
    std::error_code iterationError;
    std::filesystem::recursive_directory_iterator iterator(
        glslRoot,
        std::filesystem::directory_options::skip_permission_denied,
        iterationError);
    const std::filesystem::recursive_directory_iterator end;
    while (iterator != end)
    {
        if (iterationError)
        {
            break;
        }

        const std::filesystem::directory_entry& entry = *iterator;
        if (entry.is_regular_file(iterationError) && !iterationError)
        {
            // 根目录已在 Initialize 规范化，迭代器不跟随目录符号链接。
            // 普通文件直接减去根前缀，避免逐文件重复 weakly_canonical 的磁盘查询；
            // 文件符号链接仍解析真实目标，保留原有 physical source identity。
            std::filesystem::path relative = entry.path().lexically_relative(glslRoot);
            if (entry.is_symlink(iterationError) && !iterationError)
                relative = std::filesystem::relative(
                    entry.path(),
                    glslRoot,
                    iterationError);
            if (!iterationError && IsSourceOfTruthPath(relative))
            {
                const std::string identity =
                    relative.generic_string();
                TrackedSource source;
                source.absolutePath = entry.path();
                source.exists = true;
                source.size = entry.file_size(iterationError);
                source.lastWriteTime =
                    iterationError
                    ? std::optional<std::filesystem::file_time_type>()
                    : std::optional<std::filesystem::file_time_type>(
                          entry.last_write_time(iterationError));
                scannedSources.emplace(
                    std::move(identity),
                    std::move(source));
            }
        }
        iterationError.clear();
        iterator.increment(iterationError);
    }
}

std::string ShaderFileMonitor::HashSourceOrDefer(
    const std::filesystem::path& path) const
{
    ++hashCount;
    try
    {
        return ContentHasher::HashFile(path).ToHex();
    }
    catch (const std::exception&)
    {
        // The file is still being written or is transiently unreadable. The
        // next poll re-hashes it; no half-written content is ever committed.
        return {};
    }
}

struct ShaderFileScanWorker::Impl
{
    using Clock = std::chrono::steady_clock;
    using Interval = std::chrono::milliseconds;
    using Control = std::function<void(ShaderFileMonitor&, Interval&, bool&)>;

    Impl(const std::filesystem::path& root, Interval interval)
    {
        interval = std::max(interval, Interval(1));
        monitor.Initialize(root, Interval(0));
        worker = std::thread([this, interval] { Run(interval); });
    }

    ~Impl()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        condition.notify_all();
        worker.join();
    }

    void Run(Interval interval)
    {
        try
        {
            auto nextScan = Clock::now();
            bool suspended = false;
            std::unique_lock lock(mutex);
            const auto requestPending = [&] { return stopping || control != nullptr; };
            while (!stopping)
            {
                if (control)
                {
                    auto task = std::exchange(control, {});
                    auto refreshed = std::move(refreshIdentities);
                    const auto version = requestedControl;
                    lock.unlock();
                    task(monitor, interval, suspended);
                    const bool unstable = monitor.HasUnstableSourceChanges();
                    lock.lock();
                    for (const auto& identity : refreshed)
                    {
                        pendingObserved.erase(identity);
                        pendingChanged.erase(identity);
                    }
                    unstableSources = unstable;
                    appliedControl = version;
                    nextScan = Clock::now();
                    condition.notify_all();
                    continue;
                }
                if (suspended)
                {
                    condition.wait(lock, requestPending);
                    continue;
                }
                if (condition.wait_until(lock, nextScan, requestPending))
                    continue;
                const auto started = Clock::now();
                lock.unlock();
                auto batch = monitor.Poll();
                const bool unstable = monitor.HasUnstableSourceChanges();
                const auto count = monitor.GetScanCount();
                lock.lock();
                if (batch)
                {
                    pendingObserved.insert(batch->observedSources.begin(), batch->observedSources.end());
                    pendingChanged.insert(batch->changedSources.begin(), batch->changedSources.end());
                }
                unstableSources = unstable;
                scanCount = count;
                nextScan = started + interval;
            }
        }
        catch (...)
        {
            {
                std::lock_guard lock(mutex);
                failure = std::current_exception();
            }
            condition.notify_all();
        }
    }

    void ApplyControl(Control task, std::vector<std::string> refreshed = {})
    {
        std::unique_lock lock(mutex);
        if (failure)
            std::rethrow_exception(failure);
        if (stopping || requestedControl != appliedControl)
            throw std::logic_error("Shader scan control requires the owning thread");
        control = std::move(task);
        refreshIdentities = std::move(refreshed);
        const auto version = ++requestedControl;
        condition.notify_all();
        condition.wait(lock, [&] { return appliedControl == version || failure || stopping; });
        if (failure)
            std::rethrow_exception(failure);
    }

    ShaderFileMonitor monitor;
    std::thread worker;
    mutable std::mutex mutex;
    std::condition_variable condition;
    std::set<std::string> pendingObserved;
    std::set<std::string> pendingChanged;
    Control control;
    std::vector<std::string> refreshIdentities;
    std::exception_ptr failure;
    size_t requestedControl = 0;
    size_t appliedControl = 0;
    size_t scanCount = 0;
    bool unstableSources = false;
    bool stopping = false;
};

ShaderFileScanWorker::ShaderFileScanWorker() = default;
ShaderFileScanWorker::~ShaderFileScanWorker() = default;

void ShaderFileScanWorker::Initialize(const std::filesystem::path& shaderRoot, std::chrono::milliseconds interval)
{
    impl.reset();
    impl = std::make_unique<Impl>(shaderRoot, interval);
}

std::optional<ShaderFileMonitor::ChangeBatch> ShaderFileScanWorker::TakeChanges()
{
    if (!impl)
        return std::nullopt;
    std::set<std::string> observed;
    std::set<std::string> changed;
    {
        std::lock_guard lock(impl->mutex);
        if (impl->failure)
            std::rethrow_exception(impl->failure);
        observed.swap(impl->pendingObserved);
        changed.swap(impl->pendingChanged);
    }
    if (observed.empty() && changed.empty())
        return std::nullopt;
    return ShaderFileMonitor::ChangeBatch{
        {observed.begin(), observed.end()}, {changed.begin(), changed.end()}};
}

bool ShaderFileScanWorker::HasUnstableSourceChanges() const
{
    if (!impl)
        return false;
    std::lock_guard lock(impl->mutex);
    return impl->unstableSources;
}

size_t ShaderFileScanWorker::GetScanCount() const
{
    if (!impl)
        return 0;
    std::lock_guard lock(impl->mutex);
    return impl->scanCount;
}

void ShaderFileScanWorker::SetTestPollInterval(std::chrono::milliseconds interval)
{
    impl->ApplyControl([interval](ShaderFileMonitor&, auto& runningInterval, bool&) {
        runningInterval = std::max(interval, std::chrono::milliseconds(1));
    });
}

void ShaderFileScanWorker::SetTestScanSuspended(bool suspended)
{
    impl->ApplyControl([suspended](ShaderFileMonitor&, auto&, bool& runningSuspended) {
        runningSuspended = suspended;
    });
}

void ShaderFileScanWorker::RefreshBaselineForSources(const std::vector<std::string>& normalizedSources)
{
    impl->ApplyControl([normalizedSources](ShaderFileMonitor& monitor, auto&, bool&) {
        monitor.RefreshBaselineForSources(normalizedSources);
    }, normalizedSources);
}

} // namespace VL
