#pragma once

#include "LookupWorker.h"
#include "appearance/BedrockModel.h"

#include <chrono>
#include <stop_token>
#include <variant>

namespace leviskull {

enum class BedrockError {
    InvalidGamertag,
    UnknownGamertag,
    NoModel,
    UnsupportedModel,
    ResolverUnavailable,
    ModelUnavailable
};

using BedrockResult = std::variant<HeadModel, BedrockError>;
using XuidLookup    = std::variant<std::string, BedrockError>;

// Gamertag is a single UTF-8 path segment. This is a lookup key, not a display name.
[[nodiscard]] std::optional<std::string> bedrockGamertag(std::string_view value);
[[nodiscard]] std::string                encodeGamertag(std::string_view normalized);
[[nodiscard]] XuidLookup                 readXuid(unsigned long status, std::string_view response);
[[nodiscard]] BedrockResult              loadBedrockHead(const std::string& gamertag, std::stop_token stop = {});

struct BedrockLookup {
    using Key                         = std::string;
    using Result                      = BedrockResult;
    static constexpr auto load        = loadBedrockHead;
    static constexpr auto unavailable = BedrockError::ModelUnavailable;
    static constexpr auto queue_age   = std::chrono::seconds(20);

    static std::chrono::seconds lifetime(const Key&, const Result& result) {
        using namespace std::chrono_literals;
        const auto* error = std::get_if<BedrockError>(&result);
        if (!error) {
            return 600s;
        }
        return *error == BedrockError::ResolverUnavailable || *error == unavailable ? 5s : 30s;
    }
};

using BedrockWorker = LookupWorker<BedrockLookup>;

} // namespace leviskull
