#include "server/Inventory.h"

#include <stdexcept>
#include <string_view>

namespace leviskull::tests {
namespace {

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

struct Inventory {
    bool full       = false;
    bool failSync   = false;
    int  adds       = 0;
    int  sends      = 0;
    bool reselected = false;

    bool add(int& count) {
        ++adds;
        if (count != 1) {
            throw std::invalid_argument("add");
        }
        if (full) {
            return false;
        }
        --count;
        return true;
    }
    void sendInventory(bool selectSlot) {
        ++sends;
        reselected = selectSlot;
        if (failSync) {
            throw std::runtime_error("send");
        }
    }
};

} // namespace

void testInventoryDelivery() {
    Inventory player;
    int       count = 1;
    require(native::addHead(player, count) && count == 0 && player.adds == 1 && player.sends == 1 && !player.reselected,
            "add one head then sync the receiver without reselecting a slot");
    player.full = true;
    count       = 1;
    require(!native::addHead(player, count) && count == 1 && player.adds == 2 && player.sends == 1,
            "full inventories are unchanged and do not sync");
    player.full     = false;
    player.failSync = true;
    bool committed  = false;
    try {
        (void)native::addHead(player, count);
    } catch (const native::InventorySyncError& error) {
        committed = std::string_view(error.what()) == "send";
    }
    require(committed && count == 0 && player.adds == 3 && player.sends == 2,
            "sync failure reports the committed grant without repeating it");
    bool rejected = false;
    try {
        (void)native::addHead(player, count);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && player.sends == 2, "an add failure is not a sync failure");
}

} // namespace leviskull::tests
