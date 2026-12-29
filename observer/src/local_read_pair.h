#pragma once
#include <functional>
#include <memory>
#include <mutex>

namespace shin::generated_io { class IndexLock; }

namespace shin::observer {
class LocalQuerySession;
// Private to one dispatch. Both RPCs are validated before the first guard.
// The second request may start only under that guard's still-held publication
// lock. No token can be kept by a reader or carried into a later dispatch.
struct LocalReadLane {
    using Pin = std::shared_ptr<shin::generated_io::IndexLock>;
private:
    friend class LocalQuerySession;
    friend class LocalResidentWorker;
    explicit LocalReadLane(const LocalQuerySession* session) : owner(session) {}
    const LocalQuerySession* owner;
    std::function<void(Pin)> admit_peer;
    Pin pin;
    std::mutex* delivery_order = nullptr;
};
}
