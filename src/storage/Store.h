#pragma once

#include "appearance/Appearance.h"
#include "appearance/BedrockModel.h"
#include "appearance/ClassicSkin.h"
#include "world/Head.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

struct sqlite3;

namespace leviskull {

class SkinCache;
class SkinKeyView;

using StoredSkin = std::variant<ClassicSkin, PersonaSnapshot, HeadModel>;

struct ClassicVisual {
    std::string wire;
};

struct PersonaVisual {
    std::string wire;
};

using SkinVisual = std::variant<ClassicVisual, PersonaVisual, HeadModel>;

inline constexpr auto kStoreFilename      = "leviskull.sqlite3";
inline constexpr int  kStoreApplicationId = 0x4c534b4c; // LSKL
inline constexpr int  kStoreRevision      = 1;          // Independent of the plugin version.

// One server-thread connection. Any existing database must already be in the current format.
class Store {
public:
    explicit Store(const std::filesystem::path& path);
    ~Store();

    void                                     saveClassic(const Texture& texture);
    [[nodiscard]] std::string                saveClassic(ClassicSkinView skin);
    [[nodiscard]] std::optional<std::string> savePersona(const AvatarAppearance& appearance);
    [[nodiscard]] std::optional<std::string> saveModel(const HeadModel& model);
    [[nodiscard]] bool                       hasSkin(std::string_view key) const;
    [[nodiscard]] std::optional<StoredSkin>  loadSkin(std::string_view key) const;
    void                                     setHead(std::string_view dimension, BlockPos pos, const Head& head);
    void                                     eraseHead(std::string_view dimension, BlockPos pos);
    void                                     writeHeads(std::string_view dimension, std::span<const HeadEdit> edits);

    [[nodiscard]] std::vector<std::pair<std::string, ChunkPos>> occupiedChunks() const;
    [[nodiscard]] bool       hasHeads(std::string_view dimension, ChunkPos chunk) const;
    [[nodiscard]] ChunkHeads loadChunk(std::string_view dimension, ChunkPos chunk) const;

private:
    friend class SkinCache;

    struct CloseDatabase {
        void operator()(sqlite3* db) const noexcept;
    };
    struct Queries;
    [[nodiscard]] std::optional<SkinVisual>
    loadVisual(SkinKeyView key, bool masked, std::unique_ptr<PersonaPatch>& alternate) const;

    void        writeSkin(std::string_view key, std::string_view payload);
    std::string writeClassic(ClassicSkinView skin, std::optional<std::string_view> expectedKey);

    std::unique_ptr<sqlite3, CloseDatabase> mDb;
    std::unique_ptr<Queries>                mQueries;
};

} // namespace leviskull
