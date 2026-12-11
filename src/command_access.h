#pragma once

#include <optional>
#include <string_view>

namespace leviskull {

struct CommandAccess {
    bool members = false;
    bool member_persona = false;

    [[nodiscard]] bool mayUse(bool game_director) const noexcept
    {
        return game_director || members;
    }
    [[nodiscard]] bool mayUsePersona(bool game_director) const noexcept
    {
        return game_director || (members && member_persona);
    }
};

// Invalid or unexpected types never open access. The server stays operator-only.
[[nodiscard]] std::optional<CommandAccess> readCommandAccess(std::string_view json);

}  // namespace leviskull
