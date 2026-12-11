#pragma once

#include "commands/Messages.h"

#include "mc/world/actor/player/Player.h"

namespace leviskull {

[[nodiscard]] messages::Language serverLanguage();

template <typename Phrase, typename... Args>
void reply(const Player& player, const Phrase& phrase, const Args&... args) {
    player.sendMessage(phrase.get(serverLanguage(), args...));
}

} // namespace leviskull
