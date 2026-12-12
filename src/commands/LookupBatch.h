#pragma once

#include "Messages.h"
#include "lookup/BedrockLookup.h"
#include "lookup/JavaSkin.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace leviskull {

class SkinCache;
class Store;

struct BedrockRequest {
    std::string key;
    std::string display_name;
};

struct LookupHead {
    std::string key;
    std::string title; // Offline Bedrock titles depend on the spelling in each request.
};

using LookupOutcome = std::variant<LookupHead, messages::Text>;

struct LookupContext {
    Store&             store;
    SkinCache&         skins;
    messages::Language language;

    [[nodiscard]] LookupOutcome prepare(const JavaResult& result) const;
    [[nodiscard]] LookupOutcome prepare(const BedrockResult& result) const;
};

// A worker completion may have many waiters, or none after disconnects. Materialize its
// item data on the logical thread only for the first matching, still-online recipient.
template <typename Worker> class LookupBatch {
    using Completion = typename Worker::Completion;

public:
    explicit LookupBatch(std::optional<Worker>& worker)
        : LookupBatch(worker ? worker->takeCompleted() : std::vector<Completion>{}) {}

    explicit LookupBatch(std::vector<Completion> completed)
        : mCompleted(std::move(completed)), mOutcomes(mCompleted.size()) {}

    [[nodiscard]] bool empty() const noexcept { return mCompleted.empty(); }

    template <typename Request, typename KeyOf, typename Deliver>
    void deliver(std::optional<Request>& pending, KeyOf keyOf, const LookupContext& context, Deliver deliver) {
        if (!pending || empty()) {
            return;
        }
        const auto it = std::ranges::find(mCompleted, std::invoke(keyOf, *pending), &Completion::key);
        if (it == mCompleted.end()) {
            return;
        }
        auto request = std::move(*pending);
        pending.reset(); // A recipient callback can submit another request.
        auto& outcome = mOutcomes[it - mCompleted.begin()];
        if (!outcome) {
            // Report a storage exception once; subsequent waiters must not retry a failed write this tick.
            outcome.emplace(messages::kCreateFailed);
            *outcome = context.prepare(*it->result);
        }
        deliver(request, std::as_const(*outcome));
    }

private:
    std::vector<Completion>                   mCompleted;
    std::vector<std::optional<LookupOutcome>> mOutcomes;
};

} // namespace leviskull
