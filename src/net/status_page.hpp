#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "core/engine.hpp"

namespace mr {

// A read-only page about the server at http://localhost:<port>/, on the same
// port as everything else. It shows numbers only, never keys or values.
//
// Takes everything a client has sent so far and returns the answer, or nothing
// while the request is incomplete. The connection ends after the answer.
std::optional<std::string> answerHttp(Engine& engine, std::string_view request);

}  // namespace mr
