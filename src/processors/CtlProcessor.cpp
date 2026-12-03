#include "processors/CtlProcessor.h"

#include "persist/Json.h"

#include <CtlFunctionCall.h>
#include <CtlInterpreter.h>
#include <CtlMessage.h>
#include <CtlSimdInterpreter.h>
#include <CtlStdType.h>
#include <CtlType.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

// RawNode's own entry-point checks; their messages are already specific.
struct ContractError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// CTL reports compile and import errors through a process-wide message
// function (stderr by default) and then throws a generic exception such as
// 'Failed to load CTL module "module.1a2b3c4d"'. One router is installed once,
// before any interpreter exists, so CTL's unsynchronised global pointer is never
// swapped while a render thread may be calling CTL print(). The router forwards
// everything to the previous function and also copies messages raised on a
// thread that is currently loading a script.
thread_local std::string *tCapturedMessages = nullptr;
Ctl::MessageOutputFunction gPreviousMessageOutput = nullptr;

void routeCtlMessage(const std::string &message) {
  if (tCapturedMessages) *tCapturedMessages += message;
  if (gPreviousMessageOutput) gPreviousMessageOutput(message);
}

class ScopedCtlMessageCapture {
 public:
  ScopedCtlMessageCapture() {
    static std::once_flag installed;
    std::call_once(installed, [] { gPreviousMessageOutput = Ctl::setMessageOutputFunction(routeCtlMessage); });
    previous_ = tCapturedMessages;
    tCapturedMessages = &text_;
  }
  ~ScopedCtlMessageCapture() { tCapturedMessages = previous_; }
  ScopedCtlMessageCapture(const ScopedCtlMessageCapture &) = delete;
  ScopedCtlMessageCapture &operator=(const ScopedCtlMessageCapture &) = delete;

  const std::string &text() const { return text_; }

 private:
  std::string text_;
  std::string *previous_ = nullptr;
};

std::string trimmed(const std::string &text) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return {};
  const size_t end = text.find_last_not_of(" \t\r\n");
  return text.substr(begin, end - begin + 1);
}

bool isCaretLine(const std::string &line) {
  return line.find('^') != std::string::npos && line.find_first_not_of(" \t^") == std::string::npos;
}

void shortenCtlPath(std::string &line, const std::string &scriptDir) {
  if (!scriptDir.empty() && line.size() > scriptDir.size() && line.compare(0, scriptDir.size(), scriptDir) == 0 &&
      (line[scriptDir.size()] == '/' || line[scriptDir.size()] == '\\'))
    line.erase(0, scriptDir.size() + 1);
}

// Reduces captured CTL output to its diagnostics ("Script.ctl:3: Syntax Error."),
// dropping source echoes, caret markers and "(@errorN)" codes, and showing paths
// in the script's directory by file name.
std::string summarizeCtlMessages(const std::string &text, const std::string &scriptDir) {
  std::vector<std::string> lines;
  std::istringstream in(text);
  for (std::string line; std::getline(in, line);) lines.push_back(line);

  std::vector<std::string> diagnostics;
  for (size_t i = 0; i < lines.size(); ++i) {
    // CTL echoes the offending source line followed by a "^" marker line.
    if (i + 1 < lines.size() && isCaretLine(lines[i + 1])) {
      ++i;
      continue;
    }
    std::string line = lines[i];
    const size_t code = line.rfind("(@error");
    if (code != std::string::npos) line.erase(code);
    line = trimmed(line);
    if (line.empty() || isCaretLine(line)) continue;

    shortenCtlPath(line, scriptDir);
    if (std::find(diagnostics.begin(), diagnostics.end(), line) == diagnostics.end()) diagnostics.push_back(line);
  }

  if (diagnostics.empty()) return {};
  constexpr size_t kShown = 3;
  std::string summary = diagnostics[0];
  for (size_t i = 1; i < diagnostics.size() && i < kShown; ++i) summary += "; " + diagnostics[i];
  if (diagnostics.size() > kShown) summary += " (+" + std::to_string(diagnostics.size() - kShown) + " more)";
  return summary;
}

// CTL prefixes runtime frames with "file:line:" and an optional message.
size_t ctlLocationEnd(const std::string &line) {
  for (size_t separator = line.find(':'); separator != std::string::npos; separator = line.find(':', separator + 1)) {
    const size_t end = line.find_first_not_of("0123456789", separator + 1);
    if (end != std::string::npos && end > separator + 1 && line[end] == ':' &&
        (end + 1 == line.size() || line[end + 1] == ' ')) return end;
  }
  return std::string::npos;
}

std::string formatCtlRenderError(std::string text, const std::string &path) {
  // CTL's instruction dispatch rethrows Iex::BaseExc by value, so the
  // MaxInstExc type is lost. The pinned runtime leaves this marker in what().
  const size_t instructionLimit = text.find("Exception Ctl::MaxInstExc thrown");
  if (instructionLimit != std::string::npos)
    text.replace(instructionLimit, std::string::npos,
                 "CTL instruction limit exceeded. Check the script for a loop that may not terminate.");
  // CTL prepends a frame as each call unwinds. Outer frames can report the
  // wrong file, so keep the last location and the text that follows it.
  std::istringstream in(text);
  std::string location, message;
  for (std::string line; std::getline(in, line);) {
    line = trimmed(line);
    if (line.empty()) continue;
    const size_t end = ctlLocationEnd(line);
    if (end != std::string::npos) {
      location = line.substr(0, end + 1);
      message = trimmed(line.substr(end + 1));
    } else {
      if (!message.empty()) message += ' ';
      message += line;
    }
  }

  const fs::path script(path);
  shortenCtlPath(location, script.parent_path().string());
  std::string prefix = script.filename().string() + ":";
  if (location.rfind(prefix, 0) == 0) prefix = location;
  else if (!location.empty()) prefix += " " + location;
  return prefix + " " + (message.empty() ? "Unknown CTL render error" : message);
}

bool validVaryingFloat(const Ctl::FunctionArgPtr &arg) {
  return arg.refcount() != 0 && arg->isVarying() &&
         arg->type().cast<Ctl::FloatType>().refcount() != 0;
}

std::string canonicalScriptPath(const std::string &path) {
  std::error_code ec;
  const fs::path absolute = fs::absolute(fs::path(path), ec);
  if (ec) return path;
  const fs::path canonical = fs::weakly_canonical(absolute, ec);
  return ec ? absolute.string() : canonical.string();
}

std::string artDisplayText(const std::string &text) {
  if (text.empty() || text[0] != '$') return text;
  const size_t semi = text.find(';');
  return semi == std::string::npos ? text.substr(1) : text.substr(semi + 1);
}

struct ArtParamDefinition {
  int line;
  std::vector<persist_json::Value> items;
};

struct ArtPresetDefinition {
  int line;
  std::string label;
  std::map<std::string, persist_json::Value> values;
};

struct ArtMetadata {
  std::optional<std::string> label;
  std::map<std::string, ArtParamDefinition> parameters;
  std::vector<ArtPresetDefinition> presets;
};

// Each ART metadata line contains a tag and a JSON payload.
//   @ART-label: "Display name"
//   @ART-param: ["parameter", "Label", ...]
//   @ART-preset: ["key", "Label", {"parameter": 1.0}]
// Labels require a // prefix. The prefix is optional for parameters and presets.
// Malformed parameters and presets reject the script. Invalid labels are skipped
// and the first valid label wins, even if empty.
ArtMetadata readArtMetadata(const std::string &path, const std::string &file) {
  using persist_json::Type;
  constexpr char whitespace[] = " \t\r\n\f\v";

  ArtMetadata metadata;
  std::set<std::string> presetKeys;
  std::ifstream in(path, std::ios::binary);
  std::string line;
  for (int number = 1; std::getline(in, line); ++number) {
    size_t pos = line.find_first_not_of(whitespace);
    if (pos == std::string::npos) continue;
    const bool comment = line.compare(pos, 2, "//") == 0;
    if (comment) pos = line.find_first_not_of(whitespace, pos + 2);
    if (pos == std::string::npos) continue;

    const size_t colon = line.find(':', pos);
    if (colon == std::string::npos) continue;
    const std::string_view tag(line.data() + pos, colon - pos);
    const bool label = tag == "@ART-label" && comment && !metadata.label;
    if (!label && tag != "@ART-param" && tag != "@ART-preset") continue;

    const size_t start = line.find_first_not_of(whitespace, colon + 1);
    const std::string json = start == std::string::npos
                                 ? std::string()
                                 : line.substr(start, line.find_last_not_of(whitespace) - start + 1);
    persist_json::Value root;
    std::string error;
    const bool parsed = persist_json::read(json, root, error);
    if (label) {
      if (parsed && root.type == Type::String) metadata.label = artDisplayText(root.string);
      continue;
    }

    const std::string where = file + ":" + std::to_string(number) + ": ";
    const std::string invalid = where + "invalid " + std::string(tag) + " definition";
    // The reader's byte offset is relative to the trimmed JSON payload.
    if (!parsed) throw ContractError(invalid + ": " + error);
    auto &items = root.array;
    if (root.type != Type::Array || items.size() < 2 || items[0].type != Type::String)
      throw ContractError(invalid);

    const std::string key = items[0].string;
    if (tag == "@ART-param") {
      if (!metadata.parameters.emplace(key, ArtParamDefinition{number, std::move(items)}).second)
        throw ContractError(where + "duplicate @ART-param definition for " + key);
    } else {
      if (items.size() < 3 || items[1].type != Type::String || items[2].type != Type::Object)
        throw ContractError(invalid);
      if (!presetKeys.insert(key).second)
        throw ContractError(where + "duplicate @ART-preset definition for " + key);
      std::string display = artDisplayText(items[1].string);
      if (display.empty()) display = key;
      metadata.presets.push_back({number, std::move(display), std::move(items[2].object)});
    }
  }
  return metadata;
}

bool artInteger(const persist_json::Value &value, int &out) {
  // ART accepts integral decimal and exponent forms in addition to JSON
  // integer tokens. Check integrality and range before converting to int.
  double number;
  if (!persist_json::finiteNumber(value, number) || number != std::trunc(number) ||
      number < std::numeric_limits<int>::min() || number > std::numeric_limits<int>::max())
    return false;
  out = static_cast<int>(number);
  return true;
}

ParameterValue artScalarValue(const persist_json::Value &value, ParameterType type) {
  switch (type) {
    case ParameterType::Boolean:
      if (value.type == persist_json::Type::Boolean) return value.raw == "true";
      break;
    case ParameterType::Double: {
      double number;
      if (persist_json::finiteNumber(value, number)) return number;
      break;
    }
    case ParameterType::Integer:
    case ParameterType::Choice: {
      int number;
      if (artInteger(value, number)) return number;
      break;
    }
    default:
      break;
  }
  return {};
}

//   bool   [name, label, default?, group?, tooltip?]
//   float  [name, label, min, max, default?, step?, group?, tooltip?]
//   int    [name, label, min, max, default?, group?, tooltip?]
//   choice [name, label, [options...], default?, group?, tooltip?]  (int)
void applyArtParamDefinition(const ArtParamDefinition &def, const std::string &file, ProcessorParameter &param,
                             std::map<std::string, std::string> &groups) {
  using persist_json::Type;
  const auto &items = def.items;
  const auto bad = [&](const char *details = "") {
    return ContractError(file + ":" + std::to_string(def.line) + ": invalid @ART-param definition for " +
                         param.id + details);
  };
  if (items[1].type != Type::String) throw bad();
  const std::string label = artDisplayText(items[1].string);
  if (!label.empty()) param.label = label;

  const auto setDefault = [&](size_t index) {
    if (items.size() <= index) return;
    param.defaultValue = artScalarValue(items[index], param.type);
    if (std::holds_alternative<std::monostate>(param.defaultValue)) throw bad();
  };

  size_t groupIndex;
  if (param.type == ParameterType::Boolean) {
    if (items.size() > 5) throw bad();
    // A non-boolean slot leaves the signature default or false in effect.
    if (items.size() > 2 && items[2].type == Type::Boolean) setDefault(2);
    groupIndex = 3;
  } else if (param.type == ParameterType::Integer && items.size() > 2 && items[2].type == Type::Array) {
    const auto &options = items[2].array;
    if (items.size() > 7 || options.empty()) throw bad();
    param.type = ParameterType::Choice;
    const bool implicitValues = options.front().type == Type::String;
    for (const auto &option : options) {
      if (implicitValues) {
        if (option.type != Type::String) throw bad();
        param.choices.push_back(artDisplayText(option.string));
        param.choiceValues.push_back(static_cast<int>(param.choiceValues.size()));
      } else {
        int value;
        if (option.type != Type::Array || option.array.size() != 2 || option.array[0].type != Type::String ||
            !artInteger(option.array[1], value) || value < 0)
          throw bad();
        param.choices.push_back(artDisplayText(option.array[0].string));
        param.choiceValues.push_back(value);
      }
    }
    setDefault(3);
    groupIndex = 4;
  } else {
    const bool integer = param.type == ParameterType::Integer;
    if (items.size() < 4 || items.size() > (integer ? 7u : 8u)) throw bad();
    if (integer) {
      int min, max;
      if (!artInteger(items[2], min) || !artInteger(items[3], max)) throw bad();
      param.min = min;
      param.max = max;
    } else if (!persist_json::finiteNumber(items[2], param.min) ||
               !persist_json::finiteNumber(items[3], param.max)) {
      throw bad();
    }
    if (param.min > param.max) throw bad(" (minimum exceeds maximum)");
    param.hasRange = true;
    param.displayMin = param.min;
    param.displayMax = param.max;
    param.step = 1.0;
    setDefault(4);

    if (!integer) {
      if (items.size() > 5) {
        if (!persist_json::finiteNumber(items[5], param.step)) throw bad();
      } else if (items.size() > 4) {
        param.step = (param.max - param.min) / 100.0;
      }
    }
    groupIndex = integer ? 5 : 6;
  }

  if (items.size() > groupIndex) {
    const auto &group = items[groupIndex];
    if (group.type != Type::String) throw bad();
    if (!group.string.empty()) {
      param.parent = "__art_group__:" + group.string;
      groups.emplace(param.parent, artDisplayText(group.string));
    }
  }
  if (items.size() > groupIndex + 1) {
    const auto &tooltip = items[groupIndex + 1];
    if (tooltip.type != Type::String) throw bad();
    param.hint = artDisplayText(tooltip.string);
  }
}

// CTL argument names cannot contain ':'. This control is transient.
constexpr const char *kArtPresetParameterId = "art:preset";

}  // namespace

struct CtlProcessor::Impl {
  // Fixed after load(): which CTL inputs are exposed and how.
  struct ParameterBinding {
    ParameterBinding(const Ctl::FunctionArgPtr &input, ParameterType type) : arg(input) {
      descriptor.id = input->name();
      descriptor.label = descriptor.id;
      descriptor.type = type;
      descriptor.hasRange = false;
    }

    ProcessorParameter descriptor;
    Ctl::FunctionArgPtr arg;
    int metadataLine = std::numeric_limits<int>::max();  // Metadata-free controls follow the tagged ones.
  };

  struct ArtPreset {
    std::string label;
    std::vector<std::pair<size_t, ParameterValue>> values;
  };

  Ctl::SimdInterpreter interpreter;
  Ctl::FunctionCallPtr function;
  Ctl::FunctionArgPtr rIn;
  Ctl::FunctionArgPtr gIn;
  Ctl::FunctionArgPtr bIn;
  Ctl::FunctionArgPtr aIn;
  Ctl::FunctionArgPtr rOut;
  Ctl::FunctionArgPtr gOut;
  Ctl::FunctionArgPtr bOut;
  Ctl::FunctionArgPtr aOut;
  std::vector<ParameterBinding> exposedParameters;
  std::map<std::string, std::string> artGroups;
  std::vector<ArtPreset> artPresets;
  // Last preset explicitly chosen on this live node (1-based; 0 = "(None)").
  // Guarded by parameterMutex. Never inferred, so a restored node shows
  // "(None)": its restored parameter values are authoritative.
  int selectedPreset = 0;

  // Render execution owns the interpreter and argument registers exclusively.
  // Parameter reads and edits use the UI-facing values below and can overlap
  // preview. Each render takes a short lock to snapshot them.
  std::mutex parameterMutex;
  std::vector<ParameterValue> parameterValues;

  static ParameterType exposedParameterType(const Ctl::FunctionArgPtr &arg) {
    if (!arg.refcount() || arg->isVarying()) return ParameterType::Unsupported;
    if (arg->type().cast<Ctl::FloatType>().refcount() != 0) return ParameterType::Double;
    if (arg->type().cast<Ctl::IntType>().refcount() != 0) return ParameterType::Integer;
    if (arg->type().cast<Ctl::BoolType>().refcount() != 0) return ParameterType::Boolean;
    return ParameterType::Unsupported;
  }

  static ParameterValue readValue(const Ctl::FunctionArgPtr &arg, ParameterType type) {
    switch (type) {
      case ParameterType::Double:
        return (double)*reinterpret_cast<const float *>(arg->data());
      case ParameterType::Integer:
        return *reinterpret_cast<const int *>(arg->data());
      case ParameterType::Boolean:
        return *reinterpret_cast<const bool *>(arg->data());
      default:
        return {};
    }
  }

  static int artStepDigits(double step) {
    // ART's Adjuster derives decimal precision from the step, then rounds to
    // that many decimal places (not to the nearest step multiple).
    // Mirrors Adjuster::setLimits(), recomputing step * 10^digits on every
    // pass. This always terminates: the product either becomes an exact
    // integer or overflows to infinity, where the comparison is false.
    int digits = 0;
    while (std::fabs(step * std::pow(10.0, digits) - std::floor(step * std::pow(10.0, digits))) > 1e-12)
      ++digits;
    return digits;
  }

  static double artShapeValue(double value, double step) {
    const int digits = artStepDigits(step);
    const double scale = std::pow(10.0, digits);
    const double shaped = std::round(value * scale) / scale;
    // Beyond double precision the rounding is a no-op; avoid inf/inf = NaN.
    if (!std::isfinite(shaped)) return value;
    return shaped == -0.0 ? 0.0 : shaped;
  }

  static bool normaliseValue(const ProcessorParameter &param, const ParameterValue &value, ParameterValue &out,
                             bool fallbackToFirstChoice = false) {
    switch (param.type) {
      case ParameterType::Double: {
        const double *input = std::get_if<double>(&value);
        if (!input || !std::isfinite(*input)) return false;
        double v = *input;

        // ART's scalar controls are Adjusters. setValue() first rounds to the
        // decimal precision implied by gui_step, the GTK adjustment clamps the
        // result to the declared slider range, and getValue() rounds again.
        if (param.hasRange) {
          v = artShapeValue(v, param.step);
          v = std::clamp(v, param.min, param.max);
          // Adjuster::getValue() shapes the clamped spin value again.
          v = artShapeValue(v, param.step);
        }

        // CTL float inputs are 32-bit. For ranged ART controls, clamp before
        // this check just as ART's widget does.
        if (std::fabs(v) > std::numeric_limits<float>::max()) return false;

        // Ranged ART controls conceptually hold the UI's rounded double value;
        // unbounded/plain CTL retains the existing exact float round-trip.
        out = param.hasRange ? v : (double)(float)v;
        return true;
      }
      case ParameterType::Integer: {
        const int *input = std::get_if<int>(&value);
        if (!input) return false;
        int v = *input;
        if (param.hasRange) v = std::clamp(v, (int)param.min, (int)param.max);
        out = v;
        return true;
      }
      case ParameterType::Choice: {
        const int *v = std::get_if<int>(&value);
        if (!v) return false;
        const auto &choices = param.choiceValues;
        if (std::find(choices.begin(), choices.end(), *v) != choices.end()) {
          out = *v;
        } else if (fallbackToFirstChoice) {
          out = choices.front();
        } else {
          return false;
        }
        return true;
      }
      case ParameterType::Boolean: {
        const bool *v = std::get_if<bool>(&value);
        if (!v) return false;
        out = *v;
        return true;
      }
      default:
        return false;
    }
  }

  static void writeValue(const ParameterBinding &binding, const ParameterValue &value) {
    switch (binding.descriptor.type) {
      case ParameterType::Double:
        *reinterpret_cast<float *>(binding.arg->data()) = (float)std::get<double>(value);
        break;
      case ParameterType::Integer:
      case ParameterType::Choice:
        *reinterpret_cast<int *>(binding.arg->data()) = std::get<int>(value);
        break;
      case ParameterType::Boolean:
        *reinterpret_cast<bool *>(binding.arg->data()) = std::get<bool>(value);
        break;
      default:
        break;
    }
  }

  int findParameter(const std::string &id) const {
    for (size_t i = 0; i < exposedParameters.size(); ++i)
      if (exposedParameters[i].descriptor.id == id) return (int)i;
    return -1;
  }

  // The chosen preset stays shown while every value it maps still matches;
  // editing one of them shows "(None)". An empty preset never matches.
  int shownPresetLocked() const {
    if (selectedPreset == 0) return 0;
    const auto &values = artPresets[(size_t)selectedPreset - 1].values;
    if (values.empty()) return 0;
    for (const auto &entry : values)
      if (parameterValues[entry.first] != entry.second) return 0;
    return selectedPreset;
  }

  std::string load(const std::string &path) {
    std::vector<std::string> modulePaths = Ctl::Interpreter::modulePaths();
    const std::string parent = fs::path(path).parent_path().string();
    if (!parent.empty() && std::find(modulePaths.begin(), modulePaths.end(), parent) == modulePaths.end())
      modulePaths.insert(modulePaths.begin(), parent);
    interpreter.setUserModulePath(modulePaths, true);

    interpreter.loadFile(path);

    // Standard CTL remains the primary contract. If the module does not define
    // main(), fall back to ART's documented ART_main entry point. Other errors
    // creating main() are not hidden by the compatibility fallback.
    bool artDialect = false;
    try {
      function = interpreter.newFunctionCall("main");
    } catch (const std::exception &e) {
      if (std::string(e.what()) != "Cannot find CTL function main.") throw;
      try {
        function = interpreter.newFunctionCall("ART_main");
      } catch (const std::exception &artError) {
        if (std::string(artError.what()) != "Cannot find CTL function ART_main.") throw;
        // Not a ContractError: when compilation or an import failed, CTL's own
        // diagnostics explain why no entry point exists and are preferred.
        throw std::runtime_error("CTL script defines neither main() nor ART_main()");
      }
      artDialect = true;
    }

    if (function->returnValue()->type().cast<Ctl::VoidType>().refcount() == 0)
      throw ContractError(artDialect ? "ART_main() must return void" : "CTL main() must return void");

    std::string label;
    if (artDialect) label = loadArt(path);
    else loadStandard();
    for (const auto &binding : exposedParameters) parameterValues.push_back(binding.descriptor.defaultValue);
    return label;
  }

  std::string loadArt(const std::string &path) {
    // ART defines the first three inputs positionally as varying float RGB
    // channels, then optional spatial guides and script-defined parameters.
    // It requires exactly three varying float RGB outputs.
    if (function->numInputArgs() < 3)
      throw ContractError("ART_main() must take three varying float RGB inputs");
    if (function->numOutputArgs() != 3)
      throw ContractError("ART_main() must have exactly three varying float RGB outputs (found " +
                          std::to_string(function->numOutputArgs()) + ")");

    rIn = function->inputArg(0);
    gIn = function->inputArg(1);
    bIn = function->inputArg(2);
    rOut = function->outputArg(0);
    gOut = function->outputArg(1);
    bOut = function->outputArg(2);

    if (!validVaryingFloat(rIn) || !validVaryingFloat(gIn) || !validVaryingFloat(bIn) ||
        !validVaryingFloat(rOut) || !validVaryingFloat(gOut) || !validVaryingFloat(bOut))
      throw ContractError("ART_main() RGB inputs and outputs must be varying float");

    // Defaults follow ART's documented precedence: the @ART-param default,
    // then the CTL default in ART_main, then zero/false. The same metadata
    // also supplies presentation: labels, slider ranges/precision, groups
    // and choice menus.
    const std::string file = fs::path(path).filename().string();
    ArtMetadata metadata = readArtMetadata(path, file);
    for (size_t i = 3; i < function->numInputArgs(); ++i) {
      Ctl::FunctionArgPtr arg = function->inputArg(i);
      const std::string &name = arg->name();
      const ParameterType type = exposedParameterType(arg);
      if (type == ParameterType::Unsupported) {
        // ART reserves leading varying float inputs after RGB for guides,
        // including a single implicit luminance guide without @ART-guides.
        if (i == 3 && validVaryingFloat(arg) && metadata.parameters.count(name) == 0)
          throw ContractError("ART spatial guides are not supported (input " + name + ")");
        if (arg->isVarying())
          throw ContractError("ART CTL parameter " + name + " must be uniform, not varying");
        const Ctl::ArrayTypePtr array = arg->type().cast<Ctl::ArrayType>();
        if (array.refcount() != 0 && array->elementType().cast<Ctl::FloatType>().refcount() != 0) {
          if (array->size() == 2)
            throw ContractError("ART CTL parameter " + name + " is a hue/saturation parameter (two floats); "
                                "ART hue/saturation parameters are not supported yet");
          throw ContractError("ART CTL parameter " + name +
                              " is a curve (float array); ART curve parameters are not supported yet");
        }
        if (array.refcount() != 0)
          throw ContractError("ART CTL parameter " + name + " is an array; array parameters are not supported");
        throw ContractError("ART CTL parameter " + name +
                            " has an unsupported type; ART parameters must be float, int or bool");
      }

      ParameterBinding binding(arg, type);
      auto &param = binding.descriptor;
      const auto def = metadata.parameters.find(name);
      if (def != metadata.parameters.end()) {
        applyArtParamDefinition(def->second, file, param, artGroups);
        binding.metadataLine = def->second.line;
        metadata.parameters.erase(def);
      }

      if (std::holds_alternative<std::monostate>(param.defaultValue)) {
        if (arg->hasDefaultValue()) {
          arg->setDefaultValue();
          param.defaultValue = readValue(arg, type);
        } else {
          switch (type) {
            case ParameterType::Double: param.defaultValue = 0.0; break;
            case ParameterType::Integer: param.defaultValue = 0; break;
            case ParameterType::Boolean: param.defaultValue = false; break;
            default: break;
          }
        }
      }

      // ART's picker selects the first option for an unmapped script default.
      ParameterValue normalisedDefault;
      if (!normaliseValue(param, param.defaultValue, normalisedDefault, /*fallbackToFirstChoice=*/true))
        throw ContractError("ART CTL parameter " + name + " has an invalid default value");
      param.defaultValue = std::move(normalisedDefault);
      exposedParameters.push_back(std::move(binding));
    }

    // As in ART, metadata must describe parameters that exist.
    if (!metadata.parameters.empty()) {
      const auto &unknown = *metadata.parameters.begin();
      throw ContractError(file + ":" + std::to_string(unknown.second.line) +
                          ": @ART-param refers to unknown ART_main parameter " + unknown.first);
    }

    // ART presents controls in metadata line order. Metadata-free parameters
    // follow in signature order.
    std::stable_sort(exposedParameters.begin(), exposedParameters.end(),
                     [](const ParameterBinding &a, const ParameterBinding &b) {
                       return a.metadataLine < b.metadataLine;
                     });

    // ART presets are partial parameter maps. Selecting one changes only the
    // parameters it names; the selector itself is presentation state, not
    // edit state, so graph capture persists only the resulting parameter values.
    for (const ArtPresetDefinition &definition : metadata.presets) {
      ArtPreset preset;
      preset.label = definition.label;
      const std::string where = file + ":" + std::to_string(definition.line) + ": ";
      for (const auto &[name, json] : definition.values) {
        const int index = findParameter(name);
        if (index < 0)
          throw ContractError(where + "@ART-preset refers to unknown ART_main parameter " + name);

        const auto &param = exposedParameters[index].descriptor;
        const ParameterValue raw = artScalarValue(json, param.type);
        ParameterValue value;
        // Match ART's first-option fallback for unmapped preset choices.
        if (!normaliseValue(param, raw, value, /*fallbackToFirstChoice=*/true))
          throw ContractError(where + "invalid value for ART preset parameter " + name);
        preset.values.emplace_back(index, std::move(value));
      }
      artPresets.push_back(std::move(preset));
    }
    return metadata.label.value_or("");
  }

  void loadStandard() {
    rIn = function->findInputArg("rIn");
    gIn = function->findInputArg("gIn");
    bIn = function->findInputArg("bIn");
    aIn = function->findInputArg("aIn");
    rOut = function->findOutputArg("rOut");
    gOut = function->findOutputArg("gOut");
    bOut = function->findOutputArg("bOut");
    aOut = function->findOutputArg("aOut");

    if (!validVaryingFloat(rIn) || !validVaryingFloat(gIn) || !validVaryingFloat(bIn))
      throw ContractError("CTL main() must provide varying float rIn, gIn and bIn inputs");
    if (!validVaryingFloat(rOut) || !validVaryingFloat(gOut) || !validVaryingFloat(bOut))
      throw ContractError("CTL main() must provide varying float rOut, gOut and bOut outputs");
    if (aIn.refcount() != 0 && !validVaryingFloat(aIn))
      throw ContractError("CTL aIn must be a varying float when present");
    if (aOut.refcount() != 0 && !validVaryingFloat(aOut))
      throw ContractError("CTL aOut must be a varying float when present");

    for (size_t i = 0; i < function->numInputArgs(); ++i) {
      Ctl::FunctionArgPtr arg = function->inputArg(i);
      const std::string &name = arg->name();
      if (name == "rIn" || name == "gIn" || name == "bIn" || name == "aIn") continue;
      if (!arg->hasDefaultValue())
        throw ContractError("Unsupported required CTL input parameter: " + name);

      // Plain CTL provides a type/name/default but no UI range metadata.
      // Defaulted scalar uniform float/int/bool inputs are therefore exposed
      // through RawNode's generic parameter API as unbounded controls.
      arg->setDefaultValue();
      const ParameterType type = exposedParameterType(arg);
      if (type == ParameterType::Unsupported) continue;

      ParameterBinding binding(arg, type);
      if (!normaliseValue(binding.descriptor, readValue(arg, type), binding.descriptor.defaultValue))
        throw ContractError("CTL parameter " + name + " has a non-finite default value");
      exposedParameters.push_back(std::move(binding));
    }
  }
};

CtlProcessor::CtlProcessor(std::string path, std::string name, std::unique_ptr<Impl> impl)
    : path_(std::move(path)), name_(std::move(name)), impl_(std::move(impl)) {}

CtlProcessor::~CtlProcessor() = default;

std::unique_ptr<CtlProcessor> CtlProcessor::create(const std::string &path, std::string *error) {
  const std::string canonical = canonicalScriptPath(path);
  std::error_code ec;
  if (!fs::is_regular_file(canonical, ec)) {
    if (error) *error = "CTL file not found";
    return nullptr;
  }

  // Prefer CTL's own diagnostics over its generic load/lookup exception text.
  ScopedCtlMessageCapture capture;
  const auto ctlError = [&](const char *fallback) {
    const std::string summary = summarizeCtlMessages(capture.text(), fs::path(canonical).parent_path().string());
    return summary.empty() ? std::string(fallback) : summary;
  };

  try {
    auto impl = std::make_unique<Impl>();
    std::string artLabel = impl->load(canonical);
    if (artLabel.empty()) artLabel = fs::path(canonical).stem().string();
    if (artLabel.empty()) artLabel = "CTL";
    return std::unique_ptr<CtlProcessor>(
        new CtlProcessor(canonical, std::move(artLabel), std::move(impl)));
  } catch (const ContractError &e) {
    if (error) *error = e.what();
    return nullptr;
  } catch (const std::exception &e) {
    if (error) *error = ctlError(e.what());
    return nullptr;
  } catch (...) {
    if (error) *error = ctlError("Unknown CTL interpreter error");
    return nullptr;
  }
}

std::string CtlProcessor::identifier() const { return path_; }

std::string CtlProcessor::displayName() const { return name_; }

std::vector<ProcessorParameter> CtlProcessor::parameters() const {
  std::vector<ProcessorParameter> out;

  std::lock_guard<std::mutex> lock(impl_->parameterMutex);
  out.reserve(impl_->artGroups.size() + impl_->exposedParameters.size() + (impl_->artPresets.empty() ? 0 : 1));

  if (!impl_->artPresets.empty()) {
    ProcessorParameter preset;
    preset.id = kArtPresetParameterId;
    preset.label = "Preset";
    preset.type = ParameterType::Choice;
    preset.value = impl_->shownPresetLocked();
    preset.defaultValue = 0;
    preset.hasRange = false;
    preset.persistValue = false;
    preset.choices.push_back("(None)");
    preset.choiceValues.push_back(0);
    for (size_t i = 0; i < impl_->artPresets.size(); ++i) {
      preset.choices.push_back(impl_->artPresets[i].label);
      preset.choiceValues.push_back((int)i + 1);
    }
    out.push_back(std::move(preset));
  }

  // As in ART's panel, each group appears where its first member does, so
  // grouped and ungrouped controls keep their relative order.
  std::set<std::string> emittedGroups;
  for (size_t i = 0; i < impl_->exposedParameters.size(); ++i) {
    ProcessorParameter param = impl_->exposedParameters[i].descriptor;
    if (!param.parent.empty() && emittedGroups.insert(param.parent).second) {
      ProcessorParameter group;
      group.id = param.parent;
      const std::string &label = impl_->artGroups.at(group.id);
      group.label = label.empty() ? group.id : label;
      group.type = ParameterType::Group;
      out.push_back(std::move(group));
    }
    param.value = impl_->parameterValues[i];
    out.push_back(std::move(param));
  }
  return out;
}

bool CtlProcessor::setParameterValue(const std::string &id, const ParameterValue &value, bool notify) {
  (void)notify;

  if (id == kArtPresetParameterId && !impl_->artPresets.empty()) {
    const int *selection = std::get_if<int>(&value);
    if (!selection || *selection < 0 || *selection > (int)impl_->artPresets.size()) return false;
    std::lock_guard<std::mutex> lock(impl_->parameterMutex);
    impl_->selectedPreset = *selection;
    if (*selection == 0) return true;  // "(None)" changes no parameters.
    for (const auto &entry : impl_->artPresets[(size_t)*selection - 1].values)
      impl_->parameterValues[entry.first] = entry.second;
    return true;
  }

  const int index = impl_->findParameter(id);
  if (index < 0) return false;
  ParameterValue normalised;
  if (!Impl::normaliseValue(impl_->exposedParameters[index].descriptor, value, normalised)) return false;

  // Takes effect from the next render; never waits for one in progress.
  std::lock_guard<std::mutex> lock(impl_->parameterMutex);
  impl_->parameterValues[index] = std::move(normalised);
  return true;
}

bool CtlProcessor::resetParameter(const std::string &id, bool notify) {
  (void)notify;

  // Only script arguments have resettable values. The preset selector is transient UI state.
  const int index = impl_->findParameter(id);
  if (index < 0) return false;

  std::lock_guard<std::mutex> lock(impl_->parameterMutex);
  impl_->parameterValues[index] = impl_->exposedParameters[index].descriptor.defaultValue;
  return true;
}

bool CtlProcessor::activateParameter(const std::string &id) {
  (void)id;
  return false;
}

void CtlProcessor::setRenderSize(int width, int height) {
  (void)width;
  (void)height;
}

ProcessorResult CtlProcessor::render(const Image &input, Image &output, const RenderCancellation &cancellation) {
  if (cancellation.cancelled()) return ProcessorResult::success(); // Evaluator discards cancelled work.

  std::vector<ParameterValue> values;
  {
    std::lock_guard<std::mutex> lock(impl_->parameterMutex);
    values = impl_->parameterValues;
  }

  try {
    // One snapshot per render keeps every chunk of the frame consistent. CTL
    // rejects assignments to input parameters, so the script cannot change
    // these registers and they need no per-chunk re-application.
    for (size_t i = 0; i < impl_->exposedParameters.size(); ++i)
      Impl::writeValue(impl_->exposedParameters[i], values[i]);

    output.w = input.w;
    output.h = input.h;
    output.px.resize(input.px.size());

    const size_t pixels = (size_t)input.w * input.h;
    size_t offset = 0;
    while (offset < pixels) {
      if (cancellation.cancelled()) return ProcessorResult::success();
      const size_t count = std::min(impl_->interpreter.maxSamples(), pixels - offset);

      float *rIn = reinterpret_cast<float *>(impl_->rIn->data());
      float *gIn = reinterpret_cast<float *>(impl_->gIn->data());
      float *bIn = reinterpret_cast<float *>(impl_->bIn->data());
      float *aIn = impl_->aIn.refcount() ? reinterpret_cast<float *>(impl_->aIn->data()) : nullptr;

      for (size_t i = 0; i < count; ++i) {
        const size_t p = (offset + i) * 4;
        rIn[i] = input.px[p + 0];
        gIn[i] = input.px[p + 1];
        bIn[i] = input.px[p + 2];
        if (aIn) aIn[i] = input.px[p + 3];
      }

      impl_->function->callFunction(count);

      const float *rOut = reinterpret_cast<const float *>(impl_->rOut->data());
      const float *gOut = reinterpret_cast<const float *>(impl_->gOut->data());
      const float *bOut = reinterpret_cast<const float *>(impl_->bOut->data());
      const float *aOut = impl_->aOut.refcount()
                              ? reinterpret_cast<const float *>(impl_->aOut->data())
                              : nullptr;

      for (size_t i = 0; i < count; ++i) {
        const size_t p = (offset + i) * 4;
        output.px[p + 0] = rOut[i];
        output.px[p + 1] = gOut[i];
        output.px[p + 2] = bOut[i];
        output.px[p + 3] = aOut ? aOut[i] : input.px[p + 3];
      }

      offset += count;
    }

    return ProcessorResult::success();
  } catch (const std::exception &e) {
    return ProcessorResult::failure(-1, formatCtlRenderError(e.what(), path_));
  } catch (...) {
    return ProcessorResult::failure(-1, formatCtlRenderError({}, path_));
  }
}
