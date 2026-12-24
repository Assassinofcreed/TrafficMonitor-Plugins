#pragma once

#include <string>

#include "CodexUsageData.h"

namespace CodexUsageLiveParser
{
// Parse the stable Codex App Server response returned by
// account/rateLimits/read. This parser is transport-independent so protocol
// fixtures can be tested without starting a Codex process.
bool ParseAppServerRateLimitsJson(const std::string& json, CCodexUsageData::Snapshot& snapshot);

// Parse the legacy raw JSON returned by the internal web usage endpoint. This
// remains only for compatibility fixtures; production reads use the App Server
// parser above.
bool ParseLiveUsageJson(const std::string& json, CCodexUsageData::Snapshot& snapshot);
}
