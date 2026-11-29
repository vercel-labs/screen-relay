#pragma once

#include "core/clip-request.hpp"
#include <string>

namespace relay {
namespace macos {
/** Starts a clip recording of a resolved pixel rectangle; returns its id, or an empty string with `error`. */
std::string startClip(const ClipRequest& request, std::string& error);
/** The clip's JSON status, or an empty string for an unknown id. */
std::string clipStatusJson(const std::string& id);
/** Stops and finalizes a clip; false when the id is unknown. */
bool stopClip(const std::string& id, std::string& error);
/** The finished clip's file path, or an empty string while it is still recording or failed. */
std::string clipFilePath(const std::string& id);
/** Removes a clip and its file; false when the id is unknown. */
bool deleteClip(const std::string& id);
/** Finalizes every clip; used on shutdown. */
void stopAllClips();
}  // namespace macos
}  // namespace relay
