// Startup settings without constructing URLs or initializing ICU before content.
#include "zebkit/engine/c_api_util.h"
#include "zebkit/engine/startup_settings.h"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <optional>
#include <string_view>

#include "net/http/http_util.h"
#include "net/proxy_resolution/proxy_config.h"
#include "base/files/file_path.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/values.h"
#include "base/version_info/version_info.h"
#include "components/embedder_support/user_agent_utils.h"
#include "third_party/blink/public/common/user_agent/user_agent_metadata.h"

namespace zebkit {
namespace {

std::string_view StripLeadingDashes(std::string_view token) {
  if (token.starts_with("--"))
    return token.substr(2);
  if (token.starts_with("-"))
    return token.substr(1);
  return token;
}

bool MatchesIgnoredEntry(std::string_view entry, std::string_view switch_name,
                         std::string_view value) {
  std::string_view normalized = StripLeadingDashes(entry);
  if (normalized.empty())
    return false;
  const size_t eq = normalized.find('=');
  if (eq == std::string_view::npos)
    return normalized == switch_name;
  return normalized.substr(0, eq) == switch_name &&
         normalized.substr(eq + 1) == value;
}

bool Fields(const base::DictValue& value,
            std::initializer_list<std::string_view> fields, std::string* error) {
  for (auto [key, ignored] : value) {
    if (std::find(fields.begin(), fields.end(), key) == fields.end())
      return SetError(error, "Unknown startup setting: " + key);
  }
  return true;
}

bool Text(const base::Value& value, std::string_view name, std::string* error) {
  return (value.is_string() && value.GetString().find('\0') == std::string::npos) ||
         SetError(error, std::string(name) + ": expected a string without NUL");
}

void Switch(std::vector<std::string>* args, std::string_view name,
            std::optional<std::string> value) {
  const std::string flag = "--" + std::string(name);
  std::erase_if(*args, [&](const std::string& arg) {
    return arg == flag || arg.starts_with(flag + "=");
  });
  if (value)
    args->push_back(flag + (value->empty() ? "" : "=" + *value));
}

bool StringSwitch(const base::DictValue& settings, const char* key,
                  const char* flag, bool path, std::vector<std::string>* args,
                  std::string* error) {
  const base::Value* value = settings.Find(key);
  if (!value)
    return true;
  if (!Text(*value, key, error))
    return false;
  const std::string& text = value->GetString();
  // Not through UTF-8: that depends on the locale, which is the application's.
  if (text.empty() || (path && !base::FilePath(base::FilePath::StringType(text.begin(), text.end())).IsAbsolute()))
    return SetError(error, std::string(key) + (path ? ": expected an absolute path" : ": must not be empty"));
  if (!strcmp(key, "userAgent") && !net::HttpUtil::IsValidHeaderValue(text))
    return SetError(error, "userAgent: not a valid header value");
  if (!strcmp(key, "proxy")) {
    net::ProxyConfig::ProxyRules rules;
    rules.ParseFromString(text);
    if (rules.empty() || rules.type == net::ProxyConfig::ProxyRules::Type::EMPTY)
      return SetError(error, "proxy: not a proxy list");
  }
  Switch(args, flag, text);
  return true;
}

bool BooleanSwitch(const base::DictValue& settings, const char* key,
                   const char* flag, bool inverted, std::vector<std::string>* args,
                   std::string* error) {
  const base::Value* value = settings.Find(key);
  if (!value)
    return true;
  if (!value->is_bool())
    return SetError(error, std::string(key) + ": expected a boolean");
  Switch(args, flag, value->GetBool() != inverted ? std::make_optional(std::string()) : std::nullopt);
  return true;
}

bool HeaderText(const base::Value& value, std::string_view name,
                bool allow_empty, std::string* error) {
  if (!Text(value, name, error))
    return false;
  const std::string& text = value.GetString();
  if (!allow_empty && text.empty())
    return SetError(error, std::string(name) + ": must not be empty");
  if (!text.empty() && !net::HttpUtil::IsValidHeaderValue(text))
    return SetError(error, std::string(name) + ": not a valid header value");
  return true;
}

bool ParseBrandList(const base::Value& value, std::string_view name,
                    blink::UserAgentBrandList* out, std::string* error) {
  if (!value.is_list())
    return SetError(error, std::string(name) + ": expected an array of {brand, version} objects");
  blink::UserAgentBrandList list;
  for (const base::Value& item : value.GetList()) {
    const base::DictValue* dict = item.GetIfDict();
    if (!dict || !Fields(*dict, {"brand", "version"}, error))
      return SetError(error, std::string(name) + ": each entry must be {brand, version}");
    const base::Value* brand = dict->Find("brand");
    const base::Value* version = dict->Find("version");
    if (!brand || !version)
      return SetError(error, std::string(name) + ": each entry requires brand and version");
    if (!HeaderText(*brand, name, /*allow_empty=*/false, error) ||
        !HeaderText(*version, name, /*allow_empty=*/true, error)) {
      return false;
    }
    list.emplace_back(brand->GetString(), version->GetString());
  }
  if (out)
    *out = std::move(list);
  return true;
}

bool ApplyUserAgentMetadataDict(const base::DictValue& dict,
                                blink::UserAgentMetadata* metadata,
                                std::string* error) {
  if (!Fields(dict,
              {"brand", "brands", "fullVersionList", "fullVersion", "platform",
               "platformVersion", "architecture", "model", "mobile", "bitness",
               "wow64", "formFactors"},
              error)) {
    return false;
  }
  blink::UserAgentMetadata next =
      metadata ? *metadata : blink::UserAgentMetadata{};
  if (const base::Value* brand = dict.Find("brand")) {
    if (!HeaderText(*brand, "userAgentMetadata.brand", /*allow_empty=*/false,
                    error)) {
      return false;
    }
    int major_version = 0;
    if (metadata &&
        base::StringToInt(version_info::GetMajorVersionNumber(),
                          &major_version)) {
      next.brand_version_list = embedder_support::GenerateBrandVersionList(
          major_version, brand->GetString(),
          version_info::GetMajorVersionNumber(),
          blink::UserAgentBrandVersionType::kMajorVersion);
      next.brand_full_version_list = embedder_support::GenerateBrandVersionList(
          major_version, brand->GetString(),
          std::string(version_info::GetVersionNumber()),
          blink::UserAgentBrandVersionType::kFullVersion);
    }
  }
  if (const base::Value* brands = dict.Find("brands")) {
    if (!ParseBrandList(*brands, "userAgentMetadata.brands",
                        metadata ? &next.brand_version_list : nullptr, error)) {
      return false;
    }
  }
  if (const base::Value* full_brands = dict.Find("fullVersionList")) {
    if (!ParseBrandList(
            *full_brands, "userAgentMetadata.fullVersionList",
            metadata ? &next.brand_full_version_list : nullptr, error)) {
      return false;
    }
  }
  auto apply_string = [&](const char* key, std::string* target) -> bool {
    const base::Value* value = dict.Find(key);
    if (!value)
      return true;
    if (!HeaderText(*value, std::string("userAgentMetadata.") + key,
                    /*allow_empty=*/true, error)) {
      return false;
    }
    if (target)
      *target = value->GetString();
    return true;
  };
  if (!apply_string("fullVersion", metadata ? &next.full_version : nullptr) ||
      !apply_string("platform", metadata ? &next.platform : nullptr) ||
      !apply_string("platformVersion",
                    metadata ? &next.platform_version : nullptr) ||
      !apply_string("architecture", metadata ? &next.architecture : nullptr) ||
      !apply_string("model", metadata ? &next.model : nullptr) ||
      !apply_string("bitness", metadata ? &next.bitness : nullptr)) {
    return false;
  }
  if (const base::Value* mobile = dict.Find("mobile")) {
    if (!mobile->is_bool())
      return SetError(error, "userAgentMetadata.mobile: expected a boolean");
    next.mobile = mobile->GetBool();
  }
  if (const base::Value* wow64 = dict.Find("wow64")) {
    if (!wow64->is_bool())
      return SetError(error, "userAgentMetadata.wow64: expected a boolean");
    next.wow64 = wow64->GetBool();
  }
  if (const base::Value* factors = dict.Find("formFactors")) {
    if (!factors->is_list()) {
      return SetError(error,
                      "userAgentMetadata.formFactors: expected an array of strings");
    }
    std::vector<std::string> list;
    for (const base::Value& item : factors->GetList()) {
      if (!HeaderText(item, "userAgentMetadata.formFactors",
                      /*allow_empty=*/false, error)) {
        return false;
      }
      list.push_back(item.GetString());
    }
    next.form_factors = std::move(list);
  }
  if (metadata)
    *metadata = std::move(next);
  return true;
}

}  // namespace

bool ApplyUserAgentMetadataJson(std::string_view json,
                                blink::UserAgentMetadata* metadata,
                                std::string* error) {
  auto parsed = base::JSONReader::Read(json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_dict())
    return SetError(error, "userAgentMetadata: expected a JSON object");
  return ApplyUserAgentMetadataDict(parsed->GetDict(), metadata, error);
}

bool DefaultArgsPolicy::Ignores(std::string_view switch_name,
                                std::string_view value,
                                bool optional_default) const {
  if (ignore_all && optional_default)
    return true;
  for (const std::string& entry : ignored) {
    if (MatchesIgnoredEntry(entry, switch_name, value))
      return true;
  }
  return false;
}

bool DefaultArgsPolicy::IgnoresDisabledFeature(std::string_view feature) const {
  if (ignore_all)
    return true;
  for (const std::string& entry : ignored) {
    std::string_view normalized = StripLeadingDashes(entry);
    if (normalized == "disable-features")
      return true;
    constexpr std::string_view kPrefix = "disable-features=";
    if (normalized.starts_with(kPrefix)) {
      for (std::string_view item :
           base::SplitStringPiece(normalized.substr(kPrefix.size()), ",",
                                  base::TRIM_WHITESPACE,
                                  base::SPLIT_WANT_NONEMPTY)) {
        if (item == feature)
          return true;
      }
    }
  }
  return false;
}

bool ParseLaunchArgs(std::string_view raw, std::vector<std::string>* out,
                     std::string* error) {
  std::string_view trimmed = base::TrimWhitespaceASCII(raw, base::TRIM_ALL);
  if (trimmed.empty())
    return true;
  std::vector<std::string> parsed_args;
  if (trimmed.front() == '[') {
    auto json = base::JSONReader::Read(trimmed, base::JSON_PARSE_RFC);
    if (!json || !json->is_list())
      return SetError(error, "launch args: expected a JSON array of strings");
    for (const base::Value& item : json->GetList()) {
      if (!Text(item, "launch args", error))
        return false;
      if (item.GetString().empty())
        return SetError(error, "launch args: arguments must not be empty");
      parsed_args.push_back(item.GetString());
    }
    out->insert(out->end(), parsed_args.begin(), parsed_args.end());
    return true;
  }
  // Shell-like whitespace tokenization with single/double quotes and backslash escapes.
  std::string current;
  bool in_token = false;
  char quote = '\0';
  for (size_t i = 0; i < trimmed.size(); ++i) {
    const char ch = trimmed[i];
    if (ch == '\0')
      return SetError(error, "launch args: NUL byte is not allowed");
    if (quote == '\'') {
      if (ch == '\'') {
        quote = '\0';
      } else {
        current.push_back(ch);
      }
      continue;
    }
    if (quote == '"') {
      if (ch == '"') {
        quote = '\0';
      } else if (ch == '\\' && i + 1 < trimmed.size() &&
                 (trimmed[i + 1] == '"' || trimmed[i + 1] == '\\')) {
        current.push_back(trimmed[++i]);
      } else {
        current.push_back(ch);
      }
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(ch))) {
      if (in_token) {
        if (!current.empty())
          parsed_args.push_back(std::move(current));
        current.clear();
        in_token = false;
      }
      continue;
    }
    in_token = true;
    if (ch == '\'' || ch == '"') {
      quote = ch;
    } else if (ch == '\\' && i + 1 < trimmed.size()) {
      const char next = trimmed[++i];
      if (next == '\0')
        return SetError(error, "launch args: NUL byte is not allowed");
      current.push_back(next);
    } else {
      current.push_back(ch);
    }
  }
  if (quote != '\0')
    return SetError(error, "launch args: unterminated quote");
  if (in_token && !current.empty())
    parsed_args.push_back(std::move(current));
  out->insert(out->end(), parsed_args.begin(), parsed_args.end());
  return true;
}

void CollectIgnoreDefaultArgsSwitches(const std::vector<std::string>& args,
                                      DefaultArgsPolicy* policy) {
  if (!policy)
    return;
  constexpr std::string_view kExact = "--zebkit-ignore-default-args";
  constexpr std::string_view kPrefix = "--zebkit-ignore-default-args=";
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--")
      break;
    if (arg == kExact) {
      policy->ignore_all = true;
    } else if (arg.starts_with(kPrefix)) {
      for (std::string_view item :
           base::SplitStringPiece(std::string_view(arg).substr(kPrefix.size()),
                                  ",", base::TRIM_WHITESPACE,
                                  base::SPLIT_WANT_NONEMPTY)) {
        policy->ignored.emplace_back(item);
      }
    }
  }
}

bool ApplyStartupSettings(const char* json, std::vector<std::string>* args,
                          bool* application_integration,
                          DefaultArgsPolicy* default_args,
                          std::string* error) {
  *application_integration = false;
  if (default_args)
    *default_args = DefaultArgsPolicy{};
  if (!json)
    return true;
  auto parsed = base::JSONReader::Read(json, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_dict())
    return SetError(error, "Startup settings must be a JSON object");
  const auto& settings = parsed->GetDict();
  if (!Fields(settings, {"profileDirectory", "proxy", "userAgent", "userAgentMetadata",
                         "headless", "sandbox", "gpu", "logging", "cookies",
                         "applicationIntegration", "appearance", "chromeRuntime",
                         "args", "ignoreDefaultArgs"}, error))
    return false;
  std::vector<std::string> result = *args;
  if (!StringSwitch(settings, "profileDirectory", "user-data-dir", true, &result, error) ||
      !StringSwitch(settings, "proxy", "proxy-server", false, &result, error) ||
      !StringSwitch(settings, "userAgent", "user-agent", false, &result, error) ||
      !BooleanSwitch(settings, "headless", "headless", false, &result, error) ||
      !BooleanSwitch(settings, "sandbox", "no-sandbox", true, &result, error) ||
      !BooleanSwitch(settings, "chromeRuntime", "zebkit-chrome-runtime", false, &result, error))
    return false;
  if (const base::Value* ua_meta = settings.Find("userAgentMetadata")) {
    const base::DictValue* dict = ua_meta->GetIfDict();
    if (!dict)
      return SetError(error, "userAgentMetadata: expected an object");
    if (!ApplyUserAgentMetadataDict(*dict, nullptr, error))
      return false;
    std::string serialized;
    if (!base::JSONWriter::Write(*dict, &serialized))
      return SetError(error, "userAgentMetadata: failed to serialize");
    Switch(&result, "zebkit-ua-brand", std::nullopt);
    Switch(&result, "zebkit-ua-metadata", serialized);
  }
  if (settings.contains("proxy")) {
    for (const char* flag : {"no-proxy-server", "proxy-auto-detect", "proxy-pac-url"})
      Switch(&result, flag, std::nullopt);
  }
  if (const base::Value* gpu = settings.Find("gpu")) {
    if (!Text(*gpu, "gpu", error))
      return false;
    const auto& mode = gpu->GetString();
    if (mode != "auto" && mode != "disabled" && mode != "software")
      return SetError(error, "gpu: expected auto, disabled or software");
    for (const char* flag : {"disable-gpu", "use-gl", "use-angle", "enable-unsafe-swiftshader"})
      Switch(&result, flag, std::nullopt);
    if (mode == "disabled")
      Switch(&result, "disable-gpu", std::string());
    if (mode == "software") {
      Switch(&result, "use-gl", "angle");
      Switch(&result, "use-angle", "swiftshader-webgl");
      Switch(&result, "enable-unsafe-swiftshader", std::string());
    }
  }
  if (const base::Value* logging = settings.Find("logging")) {
    if (!logging->is_dict())
      return SetError(error, "logging: expected an object");
    const auto& log = logging->GetDict();
    if (!Fields(log, {"destination", "path", "level"}, error))
      return false;
    const base::Value* destination = log.Find("destination");
    if (!destination || !Text(*destination, "logging.destination", error))
      return SetError(error, "logging.destination: expected stderr, file or none");
    const auto& target = destination->GetString();
    if (target != "stderr" && target != "file" && target != "none")
      return SetError(error, "logging.destination: expected stderr, file or none");
    for (const char* flag : {"enable-logging", "disable-logging", "log-file"})
      Switch(&result, flag, std::nullopt);
    Switch(&result, target == "none" ? "disable-logging" : "enable-logging",
           target == "stderr" ? std::string("stderr") : std::string());
    if (target == "file") {
      if (!log.contains("path"))
        return SetError(error, "logging.path is required for file logging");
      if (!StringSwitch(log, "path", "log-file", true, &result, error))
        return false;
    } else if (log.contains("path")) {
      return SetError(error, "logging.path is only valid for file logging");
    }
    if (const base::Value* level = log.Find("level")) {
      if (!level->is_int() || level->GetInt() < 0 || level->GetInt() > 3)
        return SetError(error, "logging.level: expected an integer from 0 to 3");
      Switch(&result, "log-level", std::to_string(level->GetInt()));
    }
  }
  if (const base::Value* cookies = settings.Find("cookies")) {
    if (!cookies->is_dict())
      return SetError(error, "cookies: expected an object");
    const auto& cookie = cookies->GetDict();
    if (!Fields(cookie, {"storage", "keyDirectory", "thirdParty"}, error))
      return false;
    if (const base::Value* storage = cookie.Find("storage")) {
      if (!Text(*storage, "cookies.storage", error))
        return false;
      if (storage->GetString() != "os" && storage->GetString() != "file")
        return SetError(error, "cookies.storage: expected os or file");
      Switch(&result, "zebkit-cookie-storage", storage->GetString());
      if (storage->GetString() == "os")
        Switch(&result, "zebkit-cookie-key-directory", std::nullopt);
    }
    // Over what the settings and argv come to together.
    if (cookie.contains("keyDirectory")) {
      const std::string prefix = "--zebkit-cookie-storage=";
      bool file = false;
      for (const auto& arg : result)
        if (arg.starts_with(prefix)) file = arg.substr(prefix.size()) == "file";
      if (!file)
        return SetError(error, "cookies.keyDirectory requires file storage");
    }
    if (!StringSwitch(cookie, "keyDirectory", "zebkit-cookie-key-directory", true, &result, error) ||
        !BooleanSwitch(cookie, "thirdParty", "zebkit-allow-third-party-cookies", false, &result, error))
      return false;
  }
  bool integration = false;
  if (const base::Value* app = settings.Find("applicationIntegration")) {
    if (!app->is_bool())
      return SetError(error, "applicationIntegration: expected a boolean");
    integration = app->GetBool();
  }
  if (const base::Value* appearance = settings.Find("appearance")) {
    const base::DictValue* dict = appearance->GetIfDict();
    if (!dict)
      return SetError(error, "appearance: expected an object");
    for (auto [key, value] : *dict)
      if (key != "follow")
        return SetError(error, "appearance: unknown key " + key);
    if (const base::Value* follow = dict->Find("follow")) {
      if (!follow->is_bool())
        return SetError(error, "appearance.follow: expected a boolean");
      Switch(&result, "zebkit-follow-system-appearance",
             follow->GetBool() ? std::make_optional(std::string()) : std::nullopt);
    }
  }
  DefaultArgsPolicy policy;
  if (const base::Value* ignore = settings.Find("ignoreDefaultArgs")) {
    if (ignore->is_bool()) {
      policy.ignore_all = ignore->GetBool();
    } else if (ignore->is_list()) {
      for (const base::Value& item : ignore->GetList()) {
        if (!Text(item, "ignoreDefaultArgs", error))
          return false;
        if (item.GetString().empty())
          return SetError(error, "ignoreDefaultArgs: entries must not be empty");
        policy.ignored.push_back(item.GetString());
      }
    } else {
      return SetError(error, "ignoreDefaultArgs: expected a boolean or array of strings");
    }
  }
  if (const base::Value* extra = settings.Find("args")) {
    if (!extra->is_list())
      return SetError(error, "args: expected an array of strings");
    for (const base::Value& item : extra->GetList()) {
      if (!Text(item, "args", error))
        return false;
      if (item.GetString().empty())
        return SetError(error, "args: arguments must not be empty");
      result.push_back(item.GetString());
    }
  }
  *application_integration = integration;
  if (default_args)
    *default_args = std::move(policy);
  *args = std::move(result);
  return true;
}

}  // namespace zebkit
