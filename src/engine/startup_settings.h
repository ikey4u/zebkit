#ifndef ZEBKIT_ENGINE_STARTUP_SETTINGS_H_
#define ZEBKIT_ENGINE_STARTUP_SETTINGS_H_
#include <string>
#include <string_view>
#include <vector>

namespace blink {
struct UserAgentMetadata;
}

namespace zebkit {

struct DefaultArgsPolicy {
  bool ignore_all = false;
  std::vector<std::string> ignored;

  // True when a default engine-injected switch should be suppressed.
  // @optional_default is true for defaults suppressed by ignore_all=true.
  bool Ignores(std::string_view switch_name, std::string_view value = "",
               bool optional_default = true) const;
  // True when a feature normally appended to --disable-features should be skipped.
  bool IgnoresDisabledFeature(std::string_view feature) const;
};

// Validates completely before publishing any arguments or changing state.
bool ApplyStartupSettings(const char* json, std::vector<std::string>* args,
                          bool* application_integration,
                          DefaultArgsPolicy* default_args,
                          std::string* error);

// Applies a validated userAgentMetadata JSON object (same schema as
// startup_settings.userAgentMetadata) onto @metadata. Returns false on error.
bool ApplyUserAgentMetadataJson(std::string_view json,
                                blink::UserAgentMetadata* metadata,
                                std::string* error = nullptr);

// Parses custom launch arguments from a string (either a JSON string array
// starting with '[' or whitespace-delimited tokens with single/double quotes
// and backslash escaping). Returns false with @error on invalid input.
bool ParseLaunchArgs(std::string_view raw, std::vector<std::string>* out,
                     std::string* error = nullptr);

// Merges --zebkit-ignore-default-args[=a,b,...] switches found in @args into
// @policy.
void CollectIgnoreDefaultArgsSwitches(const std::vector<std::string>& args,
                                      DefaultArgsPolicy* policy);

}  // namespace zebkit
#endif
