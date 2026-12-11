#pragma once

#include "JavaSkin.h"
#include "LookupWorker.h"

namespace leviskull {

struct JavaLookup {
    using Key                         = JavaKey;
    using Result                      = JavaResult;
    static constexpr auto load        = loadJavaSkin;
    static constexpr auto unavailable = JavaError::Unavailable;
    static constexpr auto queue_age   = std::chrono::seconds(10);

    static std::chrono::seconds lifetime(const Key& key, const Result& result) {
        using namespace std::chrono_literals;
        if (const auto* error = std::get_if<JavaError>(&result)) {
            return *error == unavailable ? 5s : 30s;
        }
        return key.source == JavaSource::Player ? 600s : 3600s;
    }
};

using JavaWorker     = LookupWorker<JavaLookup>;
using JavaCompletion = JavaWorker::Completion;

} // namespace leviskull
