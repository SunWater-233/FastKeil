#pragma once

#include <windows.h>
#include <string_view>

namespace fk::abi {

// Source Browser owns opaque STL objects. Keep all index operations, including
// creation and teardown, with the same original DLL that owns those objects.
HMODULE LoadIndexProvider(HMODULE self, std::string_view profile, std::string_view manifest);

} // namespace fk::abi
