// Gaia's half of test_rmlui_beside_gaia.cpp. It includes no RmlUi header: both libraries' robin_hood.h have the same
// include guard, which would hide the clash.
#include <gaia.h>

#include <string>

namespace Vixen::Test {
// Puts Gaia's robin_hood::hash_bytes into the program as a function of its own (this file is compiled without
// optimisation, see CMakeLists.txt), as every generated session file does in the launcher.
std::size_t GaiaHash(const std::string& text) { return robin_hood::hash_bytes(text.data(), text.size()); }
}  // namespace Vixen::Test
