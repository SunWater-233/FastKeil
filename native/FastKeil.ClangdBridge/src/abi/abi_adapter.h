#pragma once

#include "internal_types.h"
#include "keil_version.h"

#include <memory>
#include <string>

namespace fk::abi {

std::shared_ptr<IKeilAbiAdapter> CreateV543AbiAdapter(const char* profileName = "v543");
std::shared_ptr<IKeilAbiAdapter> CreateUnsupportedAbiAdapter(std::string reason);

// Factory selecting the concrete adapter for the resolved ABI profile.
std::shared_ptr<IKeilAbiAdapter> CreateAbiAdapter(AbiProfileId profile, const KeilHostInfo& host);

} // namespace fk::abi
