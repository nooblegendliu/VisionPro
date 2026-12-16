#pragma once

#include <visionpro/workflow/tool_execution.hpp>

#include <map>
#include <memory>

namespace visionpro::workflow::detail {

// Accessed only by the serialized session management operation. Weak ownership
// preserves the lifetime of old runs without keeping historical snapshots alive.
class SessionDeviceReleases {
public:
    template<class T>
    void track(const std::shared_ptr<T>& owner, void (T::*release)(core::SolutionSessionId))
    {
        owners_.try_emplace(owner, [weak = std::weak_ptr<T>(owner), release](core::SolutionSessionId session) {
            if (auto live = weak.lock()) { ((*live).*release)(session); }
        });
    }

    void activate(const std::shared_ptr<InvocationResourceProvider>& provider, const ConfigSnapshot& snapshot)
    {
        std::erase_if(owners_, [](const auto& entry) { return entry.first.expired(); });
        if (!provider->track_device_owner(*this)) {
            track(provider, &InvocationResourceProvider::release_devices);
        }
        provider->activate_devices(snapshot);
    }

    std::size_t release(core::SolutionSessionId session) noexcept
    {
        std::size_t failed = 0;
        for (const auto& [_, release] : owners_) {
            try { release(session); }
            catch (...) { ++failed; }
        }
        owners_.clear();
        return failed;
    }

private:
    // Compare ownership only. No type-erased device object is dereferenced.
    std::map<std::weak_ptr<void>, std::function<void(core::SolutionSessionId)>, std::owner_less<>> owners_;
};

} // namespace visionpro::workflow::detail
