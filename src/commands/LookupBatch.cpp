#include "LookupBatch.h"

#include "storage/SkinCache.h"
#include "storage/Store.h"

namespace leviskull {
namespace msg = messages;
namespace {

msg::Text javaErrorText(JavaError error) {
    switch (error) {
    case JavaError::UnknownPlayer:
        return msg::kJavaPlayerNotFound;
    case JavaError::NoSkin:
        return msg::kJavaNoSkin;
    case JavaError::MissingTexture:
        return msg::kJavaTextureNotFound;
    case JavaError::InvalidTexture:
        return msg::kJavaInvalidTexture;
    case JavaError::Unavailable:
        return msg::kMojangUnavailable;
    }
    return msg::kJavaLookupFailed;
}

msg::Text bedrockErrorText(BedrockError error) {
    switch (error) {
    case BedrockError::InvalidGamertag:
        return msg::kInvalidGamertag;
    case BedrockError::UnknownGamertag:
        return msg::kUnknownGamertag;
    case BedrockError::NoModel:
        return msg::kNoModel;
    case BedrockError::UnsupportedModel:
        return msg::kUnsupportedModel;
    case BedrockError::ResolverUnavailable:
        return msg::kXboxUnavailable;
    case BedrockError::ModelUnavailable:
        return msg::kModelUnavailable;
    }
    return msg::kBedrockLookupFailed;
}

} // namespace

LookupOutcome LookupContext::prepare(const JavaResult& result) const {
    if (const auto* error = std::get_if<JavaError>(&result)) {
        return javaErrorText(*error);
    }
    const auto& skin = std::get<JavaSkin>(result);
    store.saveClassic(skin.texture);
    skins.noticeSaved(skin.texture.key);
    return LookupHead{skin.texture.key,
                      skin.player_name.empty() ? std::string(msg::kJavaTextureHead.get(language))
                                               : msg::kPlayerHead.get(language, skin.player_name)};
}

LookupOutcome LookupContext::prepare(const BedrockResult& result) const {
    if (const auto* error = std::get_if<BedrockError>(&result)) {
        return bedrockErrorText(*error);
    }
    auto id = store.saveModel(std::get<HeadModel>(result));
    if (!id) {
        return msg::kModelSaveFailed;
    }
    skins.noticeSaved(*id);
    return LookupHead{std::move(*id), {}};
}

} // namespace leviskull
