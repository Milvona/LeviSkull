#pragma once

#include <exception>
#include <stdexcept>

namespace leviskull::native {

// The item is already in the server inventory when this error reaches the command.
struct InventorySyncError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

template <typename Inventory, typename Item> [[nodiscard]] bool addHead(Inventory& player, Item& head) {
    if (!player.add(head)) {
        return false;
    }
    try {
        player.sendInventory(false); // Do not change the selected hotbar slot.
    } catch (const std::exception& error) {
        throw InventorySyncError(error.what());
    } catch (...) {
        throw InventorySyncError("unknown inventory send error");
    }
    return true;
}

} // namespace leviskull::native
