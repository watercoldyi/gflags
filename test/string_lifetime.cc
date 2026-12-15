#define GFLAGS_DLL_DECLARE_FLAG
#include <gflags/gflags.h>

#include <cstdlib>
#include <string>
#include <vector>

DECLARE_string(lifetime);

int DefaultEvaluations();
const std::string* DefinitionAddress();

namespace {
constexpr char initial[] = "initial value longer than a small string buffer";
bool shutdown_requested = false;

struct LifetimeCheck {
  LifetimeCheck() {
    if (FLAGS_lifetime != initial || &FLAGS_lifetime != DefinitionAddress())
      std::abort();
    GFLAGS_NAMESPACE::CommandLineFlagInfo info;
    if (!GFLAGS_NAMESPACE::GetCommandLineFlagInfo("lifetime", &info) ||
        info.flag_ptr != &FLAGS_lifetime) std::abort();
  }
  ~LifetimeCheck() {
    if (FLAGS_lifetime != initial || &FLAGS_lifetime != DefinitionAddress())
      std::abort();
    if (!shutdown_requested) {
      std::vector<GFLAGS_NAMESPACE::CommandLineFlagInfo> flags;
      GFLAGS_NAMESPACE::GetAllFlags(&flags);
      for (const auto& flag : flags)
        if (flag.flag_ptr == &FLAGS_lifetime && flag.current_value == initial) return;
      std::abort();
    }
  }
} check;

bool Nonempty(const char*, const std::string& value) { return !value.empty(); }
}  // namespace

int main(int argc, char**) {
  using namespace GFLAGS_NAMESPACE;
  if (DefaultEvaluations() != 1) return 1;
  const auto* address = &FLAGS_lifetime;
  if (!RegisterFlagValidator(address, Nonempty)) return 2;
  {
    FlagSaver outer;
    if (SetCommandLineOptionWithMode("lifetime", "new", SET_FLAGS_DEFAULT).empty())
      return 3;
    if (FLAGS_lifetime != "new") return 4;
    {
      FlagSaver inner;
      if (!RegisterFlagValidator(address, nullptr)) return 5;
      if (SetCommandLineOption("lifetime", "").empty()) return 6;
    }
    if (!SetCommandLineOption("lifetime", "").empty() || FLAGS_lifetime != "new")
      return 7;
    FLAGS_lifetime = "direct write";
  }
  const auto info = GetCommandLineFlagInfoOrDie("lifetime");
  if (info.current_value != initial || info.default_value != initial ||
      !info.is_default || !info.has_validator_fn || info.flag_ptr != address)
    return 8;
  if (argc > 1) {
    FlagSaver pending;
    shutdown_requested = true;
    ShutDownCommandLineFlags();
    ShutDownCommandLineFlags();
    std::vector<CommandLineFlagInfo> flags;
    GetAllFlags(&flags);
    if (!flags.empty()) return 9;
  }
  return 0;
}
