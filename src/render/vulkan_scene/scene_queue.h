#pragma once

#include "scene.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <new>
#include <type_traits>
#include <stdexcept>
#include <thread>
#include <utility>

namespace n3::vk_scene {

// The list is made once from user-provided files. Only a numeric key crosses
// from the simulation thread. A partial directory is useful to check local imports.
using SceneFiles = std::map<mission::MapKey, std::filesystem::path>;

// The prepared data is damaged or belongs to another version of the program.
struct BadMission : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline SceneFiles scene_files(const std::filesystem::path& directory) {
    SceneFiles files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const auto& path = entry.path();
        if (path.extension() != ".n3scene") continue;
        const auto key = mission::map_key(path.stem().string());
        if (!key || entry.is_symlink() || !entry.is_regular_file() || files.size() >= 128 ||
            !files.emplace(key, path).second)
            throw std::runtime_error("Invalid or ambiguous mission directory");
    }
    if (files.empty()) throw std::runtime_error("No prepared missions in directory");
    return files;
}

inline Scene load_mission(mission::MapKey key, const std::filesystem::path& path) {
    try {
        auto scene = load_scene(path, true);
        if (!key || scene.profile.key != key)
            throw std::runtime_error("Campaign filename and embedded map differ");
        return scene;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        throw BadMission(e.what());
    }
}

// There are two participants. The worker prepares private resources. The
// presenter runs only short jobs that need its loan of the queue or drained
// slots. The callback and its arguments live on the worker's stack until the
// presenter releases them. Shutdown and service() are on the same side.
template<class Queue>
class SceneQueue {
    using Key = mission::MapKey;
    struct Job {
        Key key{};
        void* data{};
        void (*invoke)(void*, Queue) noexcept {};
        bool ran{};
    };

public:
    using Import = void (*)(SceneQueue&, Key, const std::filesystem::path&);
    // From the worker, once per selection: a map of the campaign is still selected and
    // no attempt could load it, or it has no file. `data` when the reason is a BadMission.
    using Failed = void (*)(Key, const char* reason, bool data) noexcept;
    SceneQueue(mission::Selection& request, SceneFiles files, Import import, Failed failed,
               std::chrono::milliseconds pause = std::chrono::milliseconds{250})
        : request_(request), files_(std::move(files)), import_(import), failed_(failed), pause_(pause),
          worker_([this] { run(); }) {}
    ~SceneQueue() {
        request_.close();
        // A worker can be about to publish, asleep on the job, importing or
        // waiting for a GPU fence. Only an unsubmitted job can be cancelled.
        pending_.exchange(&stop_, std::memory_order_acq_rel);
        pending_.notify_one();
        worker_.join();
    }
    SceneQueue(const SceneQueue&) = delete;
    SceneQueue& operator=(const SceneQueue&) = delete;

    bool pending() const noexcept {
        const auto* job = pending_.load(std::memory_order_acquire);
        return job && job != &stop_;
    }

    // Presenter. Recheck even a stale job: the worker is waiting to reclaim it.
    void service(Queue queue) noexcept {
        auto* job = pending_.load(std::memory_order_acquire);
        if (!job || job == &stop_) return;
        if (selected(job->key)) {
            job->invoke(job->data, queue);
            job->ran = true;
        }
        pending_.store(nullptr, std::memory_order_release);
        pending_.notify_one();
    }

    bool selected(Key key) const noexcept {
        return request_.requested.load(std::memory_order_acquire) == key;
    }

    // Worker. There is never more than one job. Returning false means that
    // the supplied callback was never entered, including a stop during handoff.
    template<class F>
    bool on_present(Key key, F callback) noexcept {
        static_assert(std::is_nothrow_invocable_v<F&, Queue>);
        if (!selected(key)) return false;
        Job job{key, &callback, [](void* ptr, Queue q) noexcept {
            (*static_cast<F*>(ptr))(q);
        }};
        Job* empty = nullptr;
        if (!pending_.compare_exchange_strong(empty, &job, std::memory_order_acq_rel)) return false;
        pending_.wait(&job, std::memory_order_acquire);
        return job.ran;
    }

private:
    // Short naps, so that a new selection or the shutdown is never kept waiting.
    bool wait(Key key, std::chrono::milliseconds left) const noexcept {
        constexpr std::chrono::milliseconds nap{25};
        for (; left.count() > 0 && selected(key); left -= nap) std::this_thread::sleep_for(nap);
        return selected(key);
    }

    void run() noexcept {
        for (;;) {
            const auto revision = request_.revision.load(std::memory_order_acquire);
            const auto key = request_.requested.load(std::memory_order_acquire);
            if (key == mission::Selection::stop) return;
            const auto file = files_.find(key);
            std::array<char, 256> reason{};
            bool failed = false, data = false;
            const auto fail = [&](const char* what, bool of_data) {
                failed = true;
                data = of_data;
                std::snprintf(reason.data(), reason.size(), "%s", what);
                std::fprintf(stderr, "N3 mission import %llu: %s\n", static_cast<unsigned long long>(key), what);
            };
            // The program only starts with all the maps, so to prepare them again would not help.
            if (key && file == files_.end()) fail("the map was not prepared", false);
            // A failure can be a passing lack of memory, so try a few more times.
            for (unsigned attempt = 0; attempt < 5 && file != files_.end() && selected(key) &&
                                       !request_.matches(); ++attempt) {
                if (attempt && !wait(key, pause_ * (1 << (attempt - 1)))) break;
                failed = false;
                try {
                    import_(*this, key, file->second);
                } catch (const BadMission& e) {
                    fail(e.what(), true);
                } catch (const std::exception& e) {
                    fail(e.what(), false);
                } catch (...) {
                    fail("unknown error", false);
                }
            }
            // Without this map the whole mission would keep the guest image. After a
            // newer selection the loop starts again, even for the same map.
            if (failed && selected(key) && !request_.matches() &&
                request_.revision.load(std::memory_order_acquire) == revision)
                failed_(key, reason.data(), data);
            // A new selection while importing also advances the revision.
            request_.revision.wait(revision, std::memory_order_acquire);
        }
    }

    mission::Selection& request_;
    const SceneFiles files_;
    const Import import_;
    const Failed failed_;
    const std::chrono::milliseconds pause_;
    Job stop_{};
    std::atomic<Job*> pending_{};
    std::thread worker_;
};

}  // namespace n3::vk_scene
