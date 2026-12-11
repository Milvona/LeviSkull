#include "command_access.h"

#include <nlohmann/json.hpp>

namespace leviskull {

std::optional<CommandAccess> readCommandAccess(std::string_view text)
{
    const auto json = nlohmann::json::parse(text, nullptr, false);
    if (!json.is_object()) {
        return std::nullopt;
    }
    CommandAccess access;
    for (const auto &[key, value] : json.items()) {
        if (!value.is_boolean()) {
            return std::nullopt;
        }
        if (key == "allow_members") {
            access.members = value.get<bool>();
        }
        else if (key == "allow_member_persona") {
            access.member_persona = value.get<bool>();
        }
        else {
            return std::nullopt;
        }
    }
    if (access.member_persona && !access.members) {
        return std::nullopt;
    }
    return access;
}

}  // namespace leviskull
