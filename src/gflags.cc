// Copyright (c) 1999, Google Inc.
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
// copyright notice, this list of conditions and the following disclaimer
// in the documentation and/or other materials provided with the
// distribution.
//     * Neither the name of Google Inc. nor the names of its
// contributors may be used to endorse or promote products derived from
// this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// ---
// Revamped and reorganized by Craig Silverstein
//
// The registry binds names to the variables defined by DEFINE_*. Parsing and
// validation use the corresponding C++ type. FlagSaver takes independent copies
// so that restoring a snapshot never changes the addresses of those variables.

#include "config.h"
#include "gflags/gflags.h"

#include <cassert>
#include <cctype>
#include <cerrno>
#if defined(HAVE_FNMATCH_H)
#  include <fnmatch.h>
#elif defined(HAVE_SHLWAPI_H)
#  define NO_SHLWAPI_ISOS
#  include <windows.h>
#  include <shlwapi.h>
#endif
#include <charconv>
#include <cstdlib>
#include <iterator>
#include <cstdarg> // For va_list and related operations
#include <cstdio>
#include <cstring>

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#ifdef _MSC_VER
#  define strcasecmp _stricmp
#elif !defined(OS_WINDOWS)
#  include <strings.h>
#endif

#include "util.h"



// Special flags, type 1: the 'recursive' flags.  They set another flag's val.
GFLAGS_DEFINE_BUILTIN(string, flagfile, "", "load flags from file");
GFLAGS_DEFINE_BUILTIN(string, fromenv, "", "set flags from the environment"
                      " [use 'export FLAGS_flag1=value']");
GFLAGS_DEFINE_BUILTIN(string, tryfromenv, "", "set flags from the environment if present");

// Special flags, type 2: the 'parsing' flags.  They modify how we parse.
GFLAGS_DEFINE_BUILTIN(string, undefok, "", "comma-separated list of flag names that it is okay to specify "
                           "on the command line even if the program does not define a flag "
                           "with that name.  IMPORTANT: flags in this list that have "
                           "arguments MUST use the flag=value format");

namespace GFLAGS_NAMESPACE {

using std::map;
using std::sort;
using std::string;
using std::string_view;
using std::vector;

// This is used by the unittest to test error-exit code
void GFLAGS_DLL_DECL (*gflags_exitfunc)(int) = &exit;  // from stdlib.h


// The help message indicating that the commandline flag has been
// 'stripped'. It will not show up when doing "-help" and its
// variants. The flag is stripped if STRIP_FLAG_HELP is set to 1
// before including base/gflags.h

// This is used by this file, and also in gflags_reporting.cc
const char kStrippedFlagHelp[] = "\001\002\003\004 (unknown) \004\003\002\001";

namespace {

// There are also 'reporting' flags, in gflags_reporting.cc.

static const char kError[] = "ERROR: ";

// Indicates that undefined options are to be ignored.
// Enables deferred processing of flags in dynamically loaded libraries.
static bool allow_command_line_reparsing = false;

// Whether we should die when reporting an error.
enum DieWhenReporting { DIE, DO_NOT_DIE };

// Report Error and exit if requested.
static void ReportError(DieWhenReporting should_die, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  vfprintf(stderr, format, ap);
  va_end(ap);
  fflush(stderr);   // should be unnecessary, but cygwin's rxvt buffers stderr
  if (should_die == DIE) gflags_exitfunc(1);
}


// --------------------------------------------------------------------
// Registrations refer to flag storage. Snapshots use the same layout by value.
template <typename T>
struct FlagState {
  using Value = std::remove_reference_t<T>;
  using Argument = std::conditional_t<std::is_same_v<Value, string>, const string&, Value>;
  using Validator = bool (*)(const char*, Argument);

  T current;
  T default_value;
  Validator validator = nullptr;
  bool modified = false;
};

template <typename... Ts>
struct FlagTypes {
  using Binding = std::variant<FlagState<Ts&>...>;
  using Snapshot = std::variant<FlagState<Ts>...>;
};

using Flags = FlagTypes<bool, int32, uint32, int64, uint64, double, string>;

template <typename T>
bool ParseInteger(string_view text, T& result) {
  // Only a leading 0x changes the base. A leading zero alone is decimal.
  const bool hex = text.substr(0, 2) == "0x" || text.substr(0, 2) == "0X";
  if (hex) {
    text.remove_prefix(2);
  } else {
    const auto start = text.find_first_not_of(" \t\n\r\f\v");
    if (start == string_view::npos) return false;
    text.remove_prefix(start);
    if (text.front() == '+') {
      text.remove_prefix(1);
      if (!text.empty() && text.front() == '-') return false;
    }
  }
  if (text.empty() || (hex && text.front() == '-')) return false;

  T parsed;
  const char* end = text.data() + text.size();
  const auto [ptr, error] = std::from_chars(text.data(), end, parsed, hex ? 16 : 10);
  if (error != std::errc{} || ptr != end) return false;
  result = parsed;
  return true;
}

template <typename T>
bool ParseValue(const char* text, T& result) {
  if constexpr (std::is_same_v<T, bool>) {
    for (const char* token : {"1", "t", "true", "y", "yes"}) {
      if (strcasecmp(text, token) == 0) {
        result = true;
        return true;
      }
    }
    for (const char* token : {"0", "f", "false", "n", "no"}) {
      if (strcasecmp(text, token) == 0) {
        result = false;
        return true;
      }
    }
    return false;
  } else if constexpr (std::is_same_v<T, string>) {
    result = text;
  } else if constexpr (std::is_same_v<T, double>) {
    char* end;
    errno = 0;
    const double value = std::strtod(text, &end);
    if (errno || end == text || *end) return false;
    result = value;
  } else {
    return ParseInteger(text, result);
  }
  return true;
}

template <typename T>
string FormatValue(const T& value) {
  if constexpr (std::is_same_v<T, string>) {
    return value;
  } else if constexpr (std::is_same_v<T, bool>) {
    return value ? "true" : "false";
  } else if constexpr (std::is_same_v<T, double>) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.17g", value);
    return buffer;
  } else {
    return std::to_string(value);
  }
}

class CommandLineFlag {
 public:
  template <typename T>
  CommandLineFlag(const char* name, const char* help, const char* filename,
                  T* current, T* default_value)
      : name_(name), help_(help ? help : ""), file_(filename),
        state_(FlagState<T&>{*current, *default_value}) {}

  const char* name() const { return name_; }
  const char* help() const { return help_; }
  const char* filename() const { return file_; }
  bool IsBuiltin() const { return builtin_; }
  void MarkAsBuiltin() { builtin_ = true; }

  template <typename T>
  bool Is() const { return std::holds_alternative<FlagState<T&>>(state_); }

  const char* type_name() const {
    static constexpr const char* names[] = {
        "bool", "int32", "uint32", "int64", "uint64", "double", "string"};
    static_assert(std::size(names) == std::variant_size_v<Flags::Binding>);
    return names[state_.index()];
  }

  const void* flag_ptr() const {
    return std::visit([](const auto& state) -> const void* { return &state.current; }, state_);
  }

  string current_value() const {
    return std::visit([](const auto& state) { return FormatValue(state.current); }, state_);
  }

  bool Modified() const {
    return std::visit([](const auto& state) { return state.modified; }, state_);
  }

  bool ValidateCurrent() const {
    return std::visit([this](const auto& state) {
      return !state.validator || state.validator(name_, state.current);
    }, state_);
  }

  template <typename T>
  bool SetValidator(typename FlagState<T>::Validator fn) {
    auto* state = std::get_if<FlagState<T&>>(&state_);
    if (!state) return false;
    if (fn && state->validator && state->validator != fn) {
      LOG(WARNING) << "Ignoring RegisterValidateFunction() for flag '"
                   << name_ << "': validate-fn already registered";
      return false;
    }
    state->validator = fn;
    return true;
  }

  void FillCommandLineFlagInfo(CommandLineFlagInfo* result);
  bool Set(const char* text, FlagSettingMode mode, string* msg);
  template <typename T>
  bool SetValue(const T& value) {
    auto* state = std::get_if<FlagState<T&>>(&state_);
    return state && Assign(*state, value, SET_FLAGS_VALUE, nullptr);
  }

  Flags::Snapshot Save() const;
  void Restore(const Flags::Snapshot& snapshot);

 private:
  template <typename T>
  bool Assign(FlagState<T&>& state, const T& value, FlagSettingMode mode, string* msg);

  const char* const name_;
  const char* const help_;
  const char* const file_;
  Flags::Binding state_;
  bool builtin_ = false;
};

void CommandLineFlag::FillCommandLineFlagInfo(CommandLineFlagInfo* result) {
  result->name = name_;
  result->description = help_;
  result->filename = file_;
  result->type = type_name();
  std::visit([&](auto& state) {
    // Direct assignments to FLAGS_* bypass the registry.
    state.modified |= state.current != state.default_value;
    result->is_default = !state.modified;
    result->has_validator_fn = state.validator != nullptr;
    result->current_value = FormatValue(state.current);
    result->default_value = FormatValue(state.default_value);
    result->flag_ptr = &state.current;
  }, state_);
}

bool CommandLineFlag::Set(const char* text, FlagSettingMode mode, string* msg) {
  return std::visit([&](auto& state) {
    state.modified |= state.current != state.default_value;
    if (mode == SET_FLAG_IF_DEFAULT && state.modified) {
      if (msg) *msg = StringPrintf("%s set to %s", name_, FormatValue(state.current).c_str());
      return true;
    }

    using T = typename std::decay_t<decltype(state)>::Value;
    T value{};
    if (!ParseValue(text, value)) {
      if (msg) StringAppendF(msg, "%sillegal value '%s' specified for %s flag '%s'\n",
                             kError, text, type_name(), name_);
      return false;
    }
    return Assign(state, value, mode, msg);
  }, state_);
}

template <typename T>
bool CommandLineFlag::Assign(FlagState<T&>& state, const T& value,
                             FlagSettingMode mode, string* msg) {
  if (state.validator && !state.validator(name_, value)) {
    if (msg) StringAppendF(msg, "%sfailed validation of new value '%s' for flag '%s'\n",
                           kError, FormatValue(value).c_str(), name_);
    return false;
  }

  if (mode == SET_FLAGS_DEFAULT) {
    state.default_value = value;
    if (!state.modified) state.current = value;
  } else if (mode == SET_FLAGS_VALUE || mode == SET_FLAG_IF_DEFAULT) {
    state.current = value;
    state.modified = true;
  } else {
    return false;
  }
  if (msg) StringAppendF(msg, "%s set to %s\n", name_, FormatValue(value).c_str());
  return true;
}

Flags::Snapshot CommandLineFlag::Save() const {
  return std::visit([](const auto& state) -> Flags::Snapshot {
    using T = typename std::decay_t<decltype(state)>::Value;
    return FlagState<T>{state.current, state.default_value, state.validator, state.modified};
  }, state_);
}

void CommandLineFlag::Restore(const Flags::Snapshot& snapshot) {
  std::visit([&](const auto& saved) {
    using T = typename std::decay_t<decltype(saved)>::Value;
    auto& state = std::get<FlagState<T&>>(state_);
    // Don't write unchanged flags, which other threads may be reading directly.
    if (state.current != saved.current) state.current = saved.current;
    if (state.default_value != saved.default_value) state.default_value = saved.default_value;
    state.validator = saved.validator;
    state.modified = saved.modified;
  }, snapshot);
}

// --------------------------------------------------------------------
// FlagRegistry
//    A FlagRegistry singleton object holds all flag objects indexed
//    by their names so that if you know a flag's name (as a C
//    string), you can access or set it.  If the function is named
//    FooLocked(), you must own the registry lock before calling
//    the function; otherwise, you should *not* hold the lock, and
//    the function will acquire it itself if needed.
// --------------------------------------------------------------------

#ifdef NO_THREADS
struct RegistryMutex {
  void lock() noexcept {}
  void unlock() noexcept {}
};
#else
// Validators may read other flags while the registry is already locked.
using RegistryMutex = std::recursive_mutex;
#endif

class FlagRegistry {
 public:
  FlagRegistry() = default;

  void Clear() {
    std::lock_guard lock(mutex_);
    flags_by_ptr_.clear();
    flags_.clear();
  }

  // Store a flag in this registry.  Takes ownership of the given pointer.
  void RegisterFlag(std::unique_ptr<CommandLineFlag> flag);
  void UnregisterFlag(const void* ptr) {
    std::lock_guard lock(mutex_);
    auto it = flags_by_ptr_.find(ptr);
    if (it == flags_by_ptr_.end()) return;
    const auto* name = it->second->name();
    flags_by_ptr_.erase(it);
    flags_.erase(name);
  }

  void GetFlags(vector<CommandLineFlagInfo>* output, bool include_builtin);

  RegistryMutex& mutex() { return mutex_; }

  // Returns the flag object for the specified name, or nullptr if not found.
  CommandLineFlag* FindFlagLocked(const char* name);

  // Returns the flag object whose current-value is stored at flag_ptr.
  CommandLineFlag* FindFlagViaPtrLocked(const void* flag_ptr);

  // A fancier form of FindFlag that works correctly if name is of the
  // form flag=value.  In that case, we set key to point to flag, and
  // modify v to point to the value (if present), and return the flag
  // with the given name.  If the flag does not exist, returns nullptr
  // and sets error_message.
  CommandLineFlag* SplitArgumentLocked(const char* argument,
                                       string* key, const char** v,
                                       string* error_message);

  static FlagRegistry* GlobalRegistry();   // returns a singleton registry

 private:
  friend class GFLAGS_NAMESPACE::FlagSaverImpl;  // reads all the flags in order to copy them
  friend class CommandLineFlagParser;    // for ValidateUnmodifiedFlags

  // Flag names refer to the same static strings as CommandLineFlag::name().
  map<string_view, std::unique_ptr<CommandLineFlag>> flags_;
  map<const void*, CommandLineFlag*> flags_by_ptr_;
  RegistryMutex mutex_;

  FlagRegistry(const FlagRegistry&) = delete;
  FlagRegistry& operator=(const FlagRegistry&) = delete;
};

void FlagRegistry::RegisterFlag(std::unique_ptr<CommandLineFlag> flag) {
  std::lock_guard lock(mutex_);
  const auto [it, inserted] = flags_.try_emplace(flag->name(), std::move(flag));
  if (!inserted) {
    if (strcmp(it->second->filename(), flag->filename()) != 0) {
      ReportError(DIE, "ERROR: flag '%s' was defined more than once "
                  "(in files '%s' and '%s').\n",
                  flag->name(),
                  it->second->filename(),
                  flag->filename());
    } else {
      ReportError(DIE, "ERROR: something wrong with flag '%s' in file '%s'.  "
                  "One possibility: file '%s' is being linked both statically "
                  "and dynamically into this executable.\n",
                  flag->name(),
                  flag->filename(), flag->filename());
    }
    return;
  }
  flags_by_ptr_[it->second->flag_ptr()] = it->second.get();
}

CommandLineFlag* FlagRegistry::FindFlagLocked(const char* name) {
  auto it = flags_.find(name);
  if (it == flags_.end() && strchr(name, '-')) {
    string normalized(name);
    std::replace(normalized.begin(), normalized.end(), '-', '_');
    it = flags_.find(normalized);
  }
  return it == flags_.end() ? nullptr : it->second.get();
}

CommandLineFlag* FlagRegistry::FindFlagViaPtrLocked(const void* flag_ptr) {
  const auto it = flags_by_ptr_.find(flag_ptr);
  return it == flags_by_ptr_.end() ? nullptr : it->second;
}

CommandLineFlag* FlagRegistry::SplitArgumentLocked(const char* arg,
                                                   string* key,
                                                   const char** v,
                                                   string* error_message) {
  // Find the flag object for this option
  const char* flag_name;
  const char* value = strchr(arg, '=');
  if (value == nullptr) {
    key->assign(arg);
    *v = nullptr;
  } else {
    // Strip out the "=value" portion from arg
    key->assign(arg, value-arg);
    *v = ++value;    // advance past the '='
  }
  flag_name = key->c_str();

  CommandLineFlag* flag = FindFlagLocked(flag_name);

  if (flag == nullptr) {
    // If we can't find the flag-name, then we should return an error.
    // The one exception is if 1) the flag-name is 'nox', 2) there
    // exists a flag named 'x', and 3) 'x' is a boolean flag.
    // In that case, we want to return flag 'x'.
    if (!(flag_name[0] == 'n' && flag_name[1] == 'o')) {
      // flag-name is not 'nox', so we're not in the exception case.
      *error_message = StringPrintf("%sunknown command line flag '%s'\n",
                                    kError, key->c_str());
      return nullptr;
    }
    flag = FindFlagLocked(flag_name+2);
    if (flag == nullptr) {
      // No flag named 'x' exists, so we're not in the exception case.
      *error_message = StringPrintf("%sunknown command line flag '%s'\n",
                                    kError, key->c_str());
      return nullptr;
    }
    if (!flag->Is<bool>()) {
      // 'x' exists but is not boolean, so we're not in the exception case.
      *error_message = StringPrintf(
          "%sboolean value (%s) specified for %s command line flag\n",
          kError, key->c_str(), flag->type_name());
      return nullptr;
    }
    // We're in the exception case!
    // Make up a fake value to replace the "no" we stripped out
    key->assign(flag_name+2);   // the name without the "no"
    *v = "0";
  }

  // Assign a value if this is a boolean flag
  if (*v == nullptr && flag->Is<bool>()) {
    *v = "1";    // the --nox case was already handled, so this is the --x case
  }

  return flag;
}

FlagRegistry* FlagRegistry::GlobalRegistry() {
  static FlagRegistry registry;
  return &registry;
}

// --------------------------------------------------------------------
// CommandLineFlagParser
//    Parsing is done in two stages.  In the first, we go through
//    argv.  For every flag-like arg we can make sense of, we parse
//    it and set the appropriate FLAGS_* variable.  For every flag-
//    like arg we can't make sense of, we store it in a vector,
//    along with an explanation of the trouble.  In stage 2, we
//    handle the 'reporting' flags like --help and --mpm_version.
//    (This is via a call to HandleCommandLineHelpFlags(), in
//    gflags_reporting.cc.)
//    An optional stage 3 prints out the error messages.
//       This is a bit of a simplification.  For instance, --flagfile
//    is handled as soon as it's seen in stage 1, not in stage 2.
// --------------------------------------------------------------------

class CommandLineFlagParser {
 public:
  // The argument is the flag-registry to register the parsed flags in
  explicit CommandLineFlagParser(FlagRegistry* reg) : registry_(reg) {}
  ~CommandLineFlagParser() {}

  // Stage 1: Every time this is called, it reads all flags in argv.
  // However, it ignores all flags that have been successfully set
  // before.  Typically this is only called once, so this 'reparsing'
  // behavior isn't important.  It can be useful when trying to
  // reparse after loading a dll, though.
  uint32 ParseNewCommandLineFlags(int* argc, char*** argv, bool remove_flags);

  // Stage 2: print reporting info and exit, if requested.
  // In gflags_reporting.cc:HandleCommandLineHelpFlags().

  // Stage 3: validate all the commandline flags that have validators
  // registered and were not set/modified by ParseNewCommandLineFlags.
  void ValidateUnmodifiedFlags();

  // Stage 4: report any errors and return true if any were found.
  bool ReportErrors();

  // Set a particular command line option.  "newval" is a string
  // describing the new value that the option has been set to.  If
  // option_name does not specify a valid option name, or value is not
  // a valid value for option_name, newval is empty.  Does recursive
  // processing for --flagfile and --fromenv.  Returns the new value
  // if everything went ok, or empty-string if not.  (Actually, the
  // return-string could hold many flag/value pairs due to --flagfile.)
  // The caller must hold the registry mutex.
  string ProcessSingleOptionLocked(CommandLineFlag* flag,
                                   const char* value,
                                   FlagSettingMode set_mode);

  // Set a whole batch of command line options as specified by contentdata,
  // which is in flagfile format (and probably has been read from a flagfile).
  // Returns the new value if everything went ok, or empty-string if
  // not.  (Actually, the return-string could hold many flag/value
  // pairs due to --flagfile.)
  // The caller must hold the registry mutex.
  string ProcessOptionsFromStringLocked(const string& contentdata,
                                        FlagSettingMode set_mode);

  // These are the 'recursive' flags, defined at the top of this file.
  // Whenever we see these flags on the commandline, we must take action.
  // These are called by ProcessSingleOptionLocked and, similarly, return
  // new values if everything went ok, or the empty-string if not.
  string ProcessFlagfileLocked(const string& flagval, FlagSettingMode set_mode);
  // diff fromenv/tryfromenv
  string ProcessFromenvLocked(const string& flagval, FlagSettingMode set_mode,
                              bool errors_are_fatal);

 private:
  FlagRegistry* const registry_;
  map<string, string> error_flags_;      // map from name to error message
  // This could be a set<string>, but we reuse the map to minimize the .o size
  map<string, string> undefined_names_;  // --[flag] name was not registered
};


// Parse a list of (comma-separated) flags.
static void ParseFlagList(string_view value, vector<string>* flags) {
  while (!value.empty()) {
    const auto comma = value.find(',');
    const auto name = value.substr(0, comma);
    if (name.empty()) {
      ReportError(DIE, "ERROR: empty flaglist entry\n");
      return;
    }
    if (name.front() == '-') {
      ReportError(DIE, "ERROR: flag \"%s\" begins with '-'\n", string(name).c_str());
      return;
    }
    // Recursive options may overwrite the source flag during processing.
    flags->emplace_back(name);
    if (comma == string_view::npos) break;
    value.remove_prefix(comma + 1);
  }
}

using FileHandle = std::unique_ptr<FILE, decltype(&std::fclose)>;

static string ReadFileIntoString(const char* filename) {
  FILE* fp = nullptr;
  if ((errno = SafeFOpen(&fp, filename, "r")) != 0) {
    perror(filename);
    gflags_exitfunc(1);
    return {};
  }
  FileHandle file(fp, std::fclose);
  char buffer[8192];
  string contents;
  while (const auto n = std::fread(buffer, 1, sizeof(buffer), file.get()))
    contents.append(buffer, n);
  if (std::ferror(file.get())) {
    perror(filename);
    gflags_exitfunc(1);
    return {};
  }
  return contents;
}

uint32 CommandLineFlagParser::ParseNewCommandLineFlags(int* argc, char*** argv,
                                                       bool remove_flags) {
  int first_nonopt = *argc;        // for non-options moved to the end

  std::lock_guard lock(registry_->mutex());
  for (int i = 1; i < first_nonopt; i++) {
    char* arg = (*argv)[i];

    // Like getopt(), we permute non-option flags to be at the end.
    if (arg[0] != '-' || arg[1] == '\0') {	// must be a program argument: "-" is an argument, not a flag
      memmove((*argv) + i, (*argv) + i+1, (*argc - (i+1)) * sizeof((*argv)[i]));
      (*argv)[*argc-1] = arg;      // we go last
      first_nonopt--;              // we've been pushed onto the stack
      i--;                         // to undo the i++ in the loop
      continue;
    }
    const char* option = arg + 1;
    if (*option == '-') ++option;
    else if (strcmp(option, "h") == 0 && !registry_->FindFlagLocked("h"))
      option = "help";

    // -- alone means what it does for GNU: stop options parsing
    if (*option == '\0') {
      first_nonopt = i+1;
      break;
    }

    // Find the flag object for this option
    string key;
    const char* value;
    string error_message;
    CommandLineFlag* flag = registry_->SplitArgumentLocked(option, &key, &value,
                                                           &error_message);
    if (flag == nullptr) {
      undefined_names_[key] = "";    // value isn't actually used
      error_flags_[key] = error_message;
      continue;
    }

    if (value == nullptr) {
      // Boolean options are always assigned a value by SplitArgumentLocked()
      assert(!flag->Is<bool>());
      if (i+1 >= first_nonopt) {
        // This flag needs a value, but there is nothing available
        error_flags_[key] = (string(kError) + "flag '" + (*argv)[i] + "'"
                             + " is missing its argument");
        if (flag->help() && flag->help()[0] > '\001') {
          // Be useful in case we have a non-stripped description.
          error_flags_[key] += string("; flag description: ") + flag->help();
        }
        error_flags_[key] += "\n";
        break;    // we treat this as an unrecoverable error
      } else {
        value = (*argv)[++i];                   // read next arg for value

        // Heuristic to detect the case where someone treats a string arg
        // like a bool:
        // --my_string_var --foo=bar
        // We look for a flag of string type, whose value begins with a
        // dash, and where the flag-name and value are separated by a
        // space rather than an '='.
        // To avoid false positives, we also require the word "true"
        // or "false" in the help string.  Without this, a valid usage
        // "-lat -30.5" would trigger the warning.  The common cases we
        // want to solve talk about true and false as values.
        if (value[0] == '-'
            && flag->Is<string>()
            && (strstr(flag->help(), "true")
                || strstr(flag->help(), "false"))) {
          LOG(WARNING) << "Did you really mean to set flag '"
                       << flag->name() << "' to the value '"
                       << value << "'?";
        }
      }
    }

    // TODO(csilvers): only set a flag if we hadn't set it before here
    ProcessSingleOptionLocked(flag, value, SET_FLAGS_VALUE);
  }

  if (remove_flags) {   // Fix up argc and argv by removing command line flags
    (*argv)[first_nonopt-1] = (*argv)[0];
    (*argv) += (first_nonopt-1);
    (*argc) -= (first_nonopt-1);
    first_nonopt = 1;   // because we still don't count argv[0]
  }

  return first_nonopt;
}

string CommandLineFlagParser::ProcessFlagfileLocked(const string& flagval,
                                                    FlagSettingMode set_mode) {
  if (flagval.empty())
    return "";

  string msg;
  vector<string> filename_list;
  ParseFlagList(flagval, &filename_list);  // take a list of filenames
  for (size_t i = 0; i < filename_list.size(); ++i) {
    const char* file = filename_list[i].c_str();
    msg += ProcessOptionsFromStringLocked(ReadFileIntoString(file), set_mode);
  }
  return msg;
}

string CommandLineFlagParser::ProcessFromenvLocked(const string& flagval,
                                                   FlagSettingMode set_mode,
                                                   bool errors_are_fatal) {
  if (flagval.empty())
    return "";

  string msg;
  vector<string> flaglist;
  ParseFlagList(flagval, &flaglist);

  for (size_t i = 0; i < flaglist.size(); ++i) {
    const char* flagname = flaglist[i].c_str();
    CommandLineFlag* flag = registry_->FindFlagLocked(flagname);
    if (flag == nullptr) {
      error_flags_[flagname] =
          StringPrintf("%sunknown command line flag '%s' "
                       "(via --fromenv or --tryfromenv)\n",
                       kError, flagname);
      undefined_names_[flagname] = "";
      continue;
    }

    const string envname = string("FLAGS_") + string(flagname);
    string envval;
    if (!SafeGetEnv(envname.c_str(), envval)) {
      if (errors_are_fatal) {
        error_flags_[flagname] = (string(kError) + envname +
                                  " not found in environment\n");
      }
      continue;
    }

    // Avoid infinite recursion.
    if (envval == "fromenv" || envval == "tryfromenv") {
      error_flags_[flagname] =
          StringPrintf("%sinfinite recursion on environment flag '%s'\n",
                       kError, envval.c_str());
      continue;
    }

    msg += ProcessSingleOptionLocked(flag, envval.c_str(), set_mode);
  }
  return msg;
}

string CommandLineFlagParser::ProcessSingleOptionLocked(
    CommandLineFlag* flag, const char* value, FlagSettingMode set_mode) {
  string msg;
  if (value && !flag->Set(value, set_mode, &msg)) {
    error_flags_[flag->name()] = msg;
    return "";
  }

  // The recursive flags, --flagfile and --fromenv and --tryfromenv,
  // must be dealt with as soon as they're seen.  They will emit
  // messages of their own.
  if (strcmp(flag->name(), "flagfile") == 0) {
    msg += ProcessFlagfileLocked(FLAGS_flagfile, set_mode);

  } else if (strcmp(flag->name(), "fromenv") == 0) {
    // last arg indicates envval-not-found is fatal (unlike in --tryfromenv)
    msg += ProcessFromenvLocked(FLAGS_fromenv, set_mode, true);

  } else if (strcmp(flag->name(), "tryfromenv") == 0) {
    msg += ProcessFromenvLocked(FLAGS_tryfromenv, set_mode, false);
  }

  return msg;
}

void CommandLineFlagParser::ValidateUnmodifiedFlags() {
  std::lock_guard lock(registry_->mutex());
  for (const auto& entry : registry_->flags_) {
    const CommandLineFlag* flag = entry.second.get();
    if (flag->Modified() || flag->ValidateCurrent()) continue;

    string& error = error_flags_[flag->name()];
    if (error.empty()) {
      error = string(kError) + "--" + flag->name() +
              " must be set on the commandline (default value fails validation)\n";
    }
  }
}

bool CommandLineFlagParser::ReportErrors() {
  // error_flags_ indicates errors we saw while parsing.
  // But we ignore undefined-names if ok'ed by --undef_ok
  if (!FLAGS_undefok.empty()) {
    vector<string> flaglist;
    ParseFlagList(FLAGS_undefok, &flaglist);
    for (size_t i = 0; i < flaglist.size(); ++i) {
      // We also deal with --no<flag>, in case the flagname was boolean
      const string no_version = string("no") + flaglist[i];
      if (undefined_names_.find(flaglist[i]) != undefined_names_.end()) {
        error_flags_[flaglist[i]] = "";    // clear the error message
      } else if (undefined_names_.find(no_version) != undefined_names_.end()) {
        error_flags_[no_version] = "";
      }
    }
  }
  // Likewise, if they decided to allow reparsing, all undefined-names
  // are ok; we just silently ignore them now, and hope that a future
  // parse will pick them up somehow.
  if (allow_command_line_reparsing) {
    for (map<string, string>::const_iterator it = undefined_names_.begin();
         it != undefined_names_.end();  ++it)
      error_flags_[it->first] = "";      // clear the error message
  }

  bool found_error = false;
  string error_message;
  for (map<string, string>::const_iterator it = error_flags_.begin();
       it != error_flags_.end(); ++it) {
    if (!it->second.empty()) {
      error_message.append(it->second.data(), it->second.size());
      found_error = true;
    }
  }
  if (found_error)
    ReportError(DO_NOT_DIE, "%s", error_message.c_str());
  return found_error;
}

string CommandLineFlagParser::ProcessOptionsFromStringLocked(
    const string& contentdata, FlagSettingMode set_mode) {
  string line, retval;
  const char* flagfile_contents = contentdata.c_str();
  bool flags_are_relevant = true;   // set to false when filenames don't match
  bool in_filename_section = false;

  // We read this file a line at a time.
  while (flagfile_contents) {
    while (*flagfile_contents && isspace(*flagfile_contents))
      ++flagfile_contents;
    // Windows uses "\r\n"
    const char* line_end = strchr(flagfile_contents, '\r');
    if (line_end == nullptr)
        line_end = strchr(flagfile_contents, '\n');
    if (line_end == nullptr) {
      line.assign(flagfile_contents, strlen(flagfile_contents));
    } else {
      line.assign(flagfile_contents, line_end - flagfile_contents);
      line_end += 1;
    }
    flagfile_contents = line_end;

    // Each line can be one of four things:
    // 1) A comment line -- we skip it
    // 2) An empty line -- we skip it
    // 3) A list of filenames -- starts a new filenames+flags section
    // 4) A --flag=value line -- apply if previous filenames match
    if (line.empty() || line[0] == '#') {
      // comment or empty line; just ignore

    } else if (line[0] == '-') {    // flag
      in_filename_section = false;  // instead, it was a flag-line
      if (!flags_are_relevant)      // skip this flag; applies to someone else
        continue;

      const char* name_and_val = line.c_str() + 1;    // skip the leading -
      if (*name_and_val == '-')
        name_and_val++;                               // skip second - too
      string key;
      const char* value;
      string error_message;
      CommandLineFlag* flag = registry_->SplitArgumentLocked(name_and_val,
                                                             &key, &value,
                                                             &error_message);
      // By API, errors parsing flagfile lines are silently ignored.
      if (flag == nullptr) {
        // "WARNING: flagname '" + key + "' not found\n"
      } else if (value == nullptr) {
        // "WARNING: flagname '" + key + "' missing a value\n"
      } else {
        retval += ProcessSingleOptionLocked(flag, value, set_mode);
      }

    } else {                        // a filename!
      if (!in_filename_section) {   // start over: assume filenames don't match
        in_filename_section = true;
        flags_are_relevant = false;
      }

      // Split the line up at spaces into glob-patterns
      const char* space = line.c_str();
      for (const char* word = line.c_str(); *space; word = space+1) {
        if (flags_are_relevant)     // we can stop as soon as we match
          break;
        space = strchr(word, ' ');
        if (space == nullptr)
          space = word + strlen(word);
        const string glob(word, space - word);
        // We try matching both against the full argv0 and basename(argv0)
        if (glob == ProgramInvocationName()       // small optimization
            || glob == ProgramInvocationShortName()
#if defined(HAVE_FNMATCH_H)
            || fnmatch(glob.c_str(), ProgramInvocationName(),      FNM_PATHNAME) == 0
            || fnmatch(glob.c_str(), ProgramInvocationShortName(), FNM_PATHNAME) == 0
#elif defined(HAVE_SHLWAPI_H)
            || PathMatchSpecA(ProgramInvocationName(), glob.c_str())
            || PathMatchSpecA(ProgramInvocationShortName(), glob.c_str())
#endif
            ) {
          flags_are_relevant = true;
        }
      }
    }
  }
  return retval;
}

// --------------------------------------------------------------------
// GetFromEnv()
// AddFlagValidator()
//    These are helper functions for routines like BoolFromEnv() and
//    RegisterFlagValidator, defined below.  They're defined here so
//    they can live in the unnamed namespace (which makes friendship
//    declarations for these classes possible).
// --------------------------------------------------------------------

template<typename T>
T GetFromEnv(const char *varname, T dflt) {
  std::string valstr;
  if (SafeGetEnv(varname, valstr)) {
    T parsed{};
    if (!ParseValue(valstr.c_str(), parsed)) {
      ReportError(DIE, "ERROR: error parsing env variable '%s' with value '%s'\n",
                  varname, valstr.c_str());
    }
    return parsed;
  } else return dflt;
}

template <typename T>
bool AddFlagValidator(const T* flag_ptr, typename FlagState<T>::Validator validator) {
  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  CommandLineFlag* flag = registry->FindFlagViaPtrLocked(flag_ptr);
  if (!flag) {
    LOG(WARNING) << "Ignoring RegisterValidateFunction() for flag pointer "
                 << flag_ptr << ": no flag found at that address";
    return false;
  }
  return flag->SetValidator<T>(validator);
}

}  // end unnamed namespaces


// Now define the functions that are exported via the .h file

// --------------------------------------------------------------------
// FlagRegisterer
//    The registry owns the wrappers, while DEFINE_* owns the flag storage.
// --------------------------------------------------------------------

template <typename FlagType>
FlagRegisterer::FlagRegisterer(const char* name,
                               const char* help,
                               const char* filename,
                               FlagType* current_storage,
                               FlagType* defvalue_storage) {
  FlagRegistry::GlobalRegistry()->RegisterFlag(std::make_unique<CommandLineFlag>(
      name, help, filename, current_storage, defvalue_storage));
}

template <typename T, internal::EnableFlag<T>>
T GetFlag(const T& flag) {
  auto* registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  assert(registry->FindFlagViaPtrLocked(&flag));
  return flag;
}

template <typename T, internal::EnableFlag<T>>
bool SetFlag(T* flag, const T& value) {
  auto* registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  if constexpr (std::is_same_v<T, string>) {
    if (flag == &FLAGS_flagfile || flag == &FLAGS_fromenv || flag == &FLAGS_tryfromenv)
      return false;
  }
  auto* entry = registry->FindFlagViaPtrLocked(flag);
  return entry && entry->SetValue(value);
}

#define INSTANTIATE_FLAG_API(type)                              \
  template GFLAGS_DLL_DECL type GetFlag(const type&);           \
  template GFLAGS_DLL_DECL bool SetFlag(type*, const type&);   \
  template GFLAGS_DLL_DECL FlagRegisterer::FlagRegisterer(      \
      const char* name, const char* help, const char* filename, \
      type* current_storage, type* defvalue_storage)

INSTANTIATE_FLAG_API(bool);
INSTANTIATE_FLAG_API(int32);
INSTANTIATE_FLAG_API(uint32);
INSTANTIATE_FLAG_API(int64);
INSTANTIATE_FLAG_API(uint64);
INSTANTIATE_FLAG_API(double);
INSTANTIATE_FLAG_API(std::string);

#undef INSTANTIATE_FLAG_API

// --------------------------------------------------------------------
// GetAllFlags()
//    The main way the FlagRegistry class exposes its data.  This
//    returns, as strings, all the info about all the flags in
//    the main registry, sorted first by filename they are defined
//    in, and then by flagname.
// --------------------------------------------------------------------

struct FilenameFlagnameCmp {
  bool operator()(const CommandLineFlagInfo& a,
                  const CommandLineFlagInfo& b) const {
    int cmp = strcmp(a.filename.c_str(), b.filename.c_str());
    if (cmp == 0)
      cmp = strcmp(a.name.c_str(), b.name.c_str());  // secondary sort key
    return cmp < 0;
  }
};

bool MarkFlagAsBuiltin(const void* flag_ptr) {
  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  CommandLineFlag* flag = registry->FindFlagViaPtrLocked(flag_ptr);
  assert(flag != nullptr);
  flag->MarkAsBuiltin();
  return true;
}

void FlagRegistry::GetFlags(vector<CommandLineFlagInfo>* output, bool include_builtin) {
  std::lock_guard lock(mutex_);
  for (const auto& entry : flags_) {
    const auto& flag = entry.second;
    if (!include_builtin && flag->IsBuiltin()) continue;
    flag->FillCommandLineFlagInfo(&output->emplace_back());
  }
}

void GetApplicationFlags(vector<CommandLineFlagInfo>* flags) {
  FlagRegistry::GlobalRegistry()->GetFlags(flags, false);
}

void GetAllFlags(vector<CommandLineFlagInfo>* OUTPUT) {
  FlagRegistry::GlobalRegistry()->GetFlags(OUTPUT, true);
  // Now sort the flags, first by filename they occur in, then alphabetically
  sort(OUTPUT->begin(), OUTPUT->end(), FilenameFlagnameCmp());
}

// --------------------------------------------------------------------
// SetArgv()
// GetArgvs()
// GetArgv()
// GetArgv0()
// ProgramInvocationName()
// ProgramInvocationShortName()
// SetUsageMessage()
// ProgramUsage()
//    Functions to set and get argv.  Typically the setter is called
//    by ParseCommandLineFlags.  Also can get the ProgramUsage string,
//    set by SetUsageMessage.
// --------------------------------------------------------------------

// These values are not protected by a Mutex because they are normally
// set only once during program startup.
static string argv0("UNKNOWN");  // just the program name
static string cmdline;           // the entire command-line
static string program_usage;
static vector<string> argvs;
static uint32 argv_sum = 0;

void SetArgv(int argc, const char** argv) {
  static bool called_set_argv = false;
  if (called_set_argv) return;
  called_set_argv = true;

  assert(argc > 0); // every program has at least a name
  argv0 = argv[0];

  cmdline.clear();
  for (int i = 0; i < argc; i++) {
    if (i != 0) cmdline += " ";
    cmdline += argv[i];
    argvs.push_back(argv[i]);
  }

  // Compute a simple sum of all the chars in argv
  argv_sum = 0;
  for (string::const_iterator c = cmdline.begin(); c != cmdline.end(); ++c) {
    argv_sum += *c;
  }
}

const vector<string>& GetArgvs() { return argvs; }
const char* GetArgv()            { return cmdline.c_str(); }
const char* GetArgv0()           { return argv0.c_str(); }
uint32 GetArgvSum()              { return argv_sum; }
const char* ProgramInvocationName() {             // like the GNU libc fn
  return GetArgv0();
}
const char* ProgramInvocationShortName() {        // like the GNU libc fn
  size_t pos = argv0.rfind('/');
#ifdef OS_WINDOWS
  if (pos == string::npos) pos = argv0.rfind('\\');
#endif
  return (pos == string::npos ? argv0.c_str() : (argv0.c_str() + pos + 1));
}

void SetUsageMessage(const string& usage) {
  program_usage = usage;
}

const char* UsageMessage() {
  return program_usage.c_str();
}

const char* ProgramUsage() {
  if (program_usage.empty()) {
    return "Warning: SetUsageMessage() never called";
  }
  return UsageMessage();
}

// --------------------------------------------------------------------
// SetVersionString()
// VersionString()
// --------------------------------------------------------------------

static string version_string;

void SetVersionString(const string& version) {
  version_string = version;
}

const char* VersionString() {
  return version_string.c_str();
}


// --------------------------------------------------------------------
// GetCommandLineOption()
// GetCommandLineFlagInfo()
// GetCommandLineFlagInfoOrDie()
// SetCommandLineOption()
// SetCommandLineOptionWithMode()
//    The programmatic way to set a flag's value, using a string
//    for its name rather than the variable itself (that is,
//    SetCommandLineOption("foo", x) rather than FLAGS_foo = x).
//    There's also a bit more flexibility here due to the various
//    set-modes, but typically these are used when you only have
//    that flag's name as a string, perhaps at runtime.
//    All of these work on the default, global registry.
//       For GetCommandLineOption, return false if no such flag
//    is known, true otherwise.  We clear "value" if a suitable
//    flag is found.
// --------------------------------------------------------------------


bool GetCommandLineOption(const char* name, string* value) {
  if (nullptr == name)
    return false;
  assert(value);

  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  CommandLineFlag* flag = registry->FindFlagLocked(name);
  if (flag == nullptr) {
    return false;
  } else {
    *value = flag->current_value();
    return true;
  }
}

bool GetCommandLineFlagInfo(const char* name, CommandLineFlagInfo* OUTPUT) {
  if (nullptr == name) return false;
  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  CommandLineFlag* flag = registry->FindFlagLocked(name);
  if (flag == nullptr) {
    return false;
  } else {
    assert(OUTPUT);
    flag->FillCommandLineFlagInfo(OUTPUT);
    return true;
  }
}

CommandLineFlagInfo GetCommandLineFlagInfoOrDie(const char* name) {
  CommandLineFlagInfo info;
  if (!GetCommandLineFlagInfo(name, &info)) {
    fprintf(stderr, "FATAL ERROR: flag name '%s' doesn't exist\n", name);
    gflags_exitfunc(1);    // almost certainly gflags_exitfunc()
  }
  return info;
}

string SetCommandLineOptionWithMode(const char* name, const char* value,
                                    FlagSettingMode set_mode) {
  string result;
  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  std::lock_guard lock(registry->mutex());
  CommandLineFlag* flag = registry->FindFlagLocked(name);
  if (flag) {
    CommandLineFlagParser parser(registry);
    result = parser.ProcessSingleOptionLocked(flag, value, set_mode);
    if (!result.empty()) {   // in the error case, we've already logged
      // Could consider logging this change
    }
  }
  // The API of this function is that we return empty string on error
  return result;
}

string SetCommandLineOption(const char* name, const char* value) {
  return SetCommandLineOptionWithMode(name, value, SET_FLAGS_VALUE);
}

// --------------------------------------------------------------------
// FlagSaver
// --------------------------------------------------------------------

class FlagSaverImpl {
 public:
  explicit FlagSaverImpl(FlagRegistry* registry) : registry_(registry) {
    std::lock_guard lock(registry_->mutex());
    saved_.reserve(registry_->flags_.size());
    for (const auto& entry : registry_->flags_by_ptr_)
      saved_.emplace_back(entry.first, entry.second->Save());
  }

  void RestoreToRegistry() {
    std::lock_guard lock(registry_->mutex());
    for (const auto& [ptr, snapshot] : saved_) {
      if (auto* flag = registry_->FindFlagViaPtrLocked(ptr))
        flag->Restore(snapshot);
    }
  }

 private:
  FlagRegistry* const registry_;
  vector<std::pair<const void*, Flags::Snapshot>> saved_;
};

FlagSaver::FlagSaver()
    : impl_(std::make_unique<FlagSaverImpl>(FlagRegistry::GlobalRegistry())) {}

FlagSaver::~FlagSaver() {
  impl_->RestoreToRegistry();
}

// --------------------------------------------------------------------
// CommandlineFlagsIntoString()
// ReadFlagsFromString()
// AppendFlagsIntoFile()
// ReadFromFlagsFile()
//    These are mostly-deprecated routines that stick the
//    commandline flags into a file/string and read them back
//    out again.  I can see a use for CommandlineFlagsIntoString,
//    for creating a flagfile, but the rest don't seem that useful
//    -- some, I think, are a poor-man's attempt at FlagSaver --
//    and are included only until we can delete them from callers.
//    Note they don't save --flagfile flags (though they do save
//    the result of having called the flagfile, of course).
// --------------------------------------------------------------------

static string TheseCommandlineFlagsIntoString(
    const vector<CommandLineFlagInfo>& flags) {
  vector<CommandLineFlagInfo>::const_iterator i;

  size_t retval_space = 0;
  for (i = flags.begin(); i != flags.end(); ++i) {
    // An (over)estimate of how much space it will take to print this flag
    retval_space += i->name.length() + i->current_value.length() + 5;
  }

  string retval;
  retval.reserve(retval_space);
  for (i = flags.begin(); i != flags.end(); ++i) {
    retval += "--";
    retval += i->name;
    retval += "=";
    retval += i->current_value;
    retval += "\n";
  }
  return retval;
}

string CommandlineFlagsIntoString() {
  vector<CommandLineFlagInfo> sorted_flags;
  GetAllFlags(&sorted_flags);
  return TheseCommandlineFlagsIntoString(sorted_flags);
}

bool ReadFlagsFromString(const string& flagfilecontents,
                         const char* /*prog_name*/,  // TODO(csilvers): nix this
                         bool errors_are_fatal) {
  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  FlagSaverImpl saved_states(registry);

  CommandLineFlagParser parser(registry);
  {
    std::lock_guard lock(registry->mutex());
    parser.ProcessOptionsFromStringLocked(flagfilecontents, SET_FLAGS_VALUE);
  }
  // Should we handle --help and such when reading flags from a string?  Sure.
  HandleCommandLineHelpFlags();
  if (parser.ReportErrors()) {
    // Error.  Restore all global flags to their previous values.
    if (errors_are_fatal)
      gflags_exitfunc(1);
    saved_states.RestoreToRegistry();
    return false;
  }
  return true;
}

// TODO(csilvers): nix prog_name in favor of ProgramInvocationShortName()
bool AppendFlagsIntoFile(const string& filename, const char *prog_name) {
  FILE *fp;
  if (SafeFOpen(&fp, filename.c_str(), "a") != 0) {
    return false;
  }

  FileHandle file(fp, std::fclose);
  if (prog_name)
    fprintf(file.get(), "%s\n", prog_name);

  vector<CommandLineFlagInfo> flags;
  GetAllFlags(&flags);
  // But we don't want --flagfile, which leads to weird recursion issues
  vector<CommandLineFlagInfo>::iterator i;
  for (i = flags.begin(); i != flags.end(); ++i) {
    if (strcmp(i->name.c_str(), "flagfile") == 0) {
      flags.erase(i);
      break;
    }
  }
  return fprintf(file.get(), "%s", TheseCommandlineFlagsIntoString(flags).c_str()) >= 0 &&
         std::fflush(file.get()) == 0;
}

bool ReadFromFlagsFile(const string& filename, const char* prog_name,
                       bool errors_are_fatal) {
  return ReadFlagsFromString(ReadFileIntoString(filename.c_str()),
                             prog_name, errors_are_fatal);
}


// --------------------------------------------------------------------
// BoolFromEnv()
// Int32FromEnv()
// Uint32FromEnv()
// Int64FromEnv()
// Uint64FromEnv()
// DoubleFromEnv()
// StringFromEnv()
//    Reads the value from the environment and returns it.
//    Example usage:
//       DEFINE_bool(myflag, BoolFromEnv("MYFLAG_DEFAULT", false), "whatever");
// --------------------------------------------------------------------

bool BoolFromEnv(const char *v, bool dflt) {
  return GetFromEnv(v, dflt);
}
int32 Int32FromEnv(const char *v, int32 dflt) {
  return GetFromEnv(v, dflt);
}
uint32 Uint32FromEnv(const char *v, uint32 dflt) {
  return GetFromEnv(v, dflt);
}
int64 Int64FromEnv(const char *v, int64 dflt)    {
  return GetFromEnv(v, dflt);
}
uint64 Uint64FromEnv(const char *v, uint64 dflt) {
  return GetFromEnv(v, dflt);
}
double DoubleFromEnv(const char *v, double dflt) {
  return GetFromEnv(v, dflt);
}

#ifdef _MSC_VER
#  pragma warning(push)
#  pragma warning(disable: 4996) // ignore getenv security warning
#endif
const char *StringFromEnv(const char *varname, const char *dflt) {
  const char* const val = getenv(varname);
  return val ? val : dflt;
}
#ifdef _MSC_VER
#  pragma warning(pop)
#endif


// --------------------------------------------------------------------
// RegisterFlagValidator()
//    RegisterFlagValidator() is the function that clients use to
//    'decorate' a flag with a validation function.  Once this is
//    done, every time the flag is set (including when the flag
//    is parsed from argv), the validator-function is called.
//       These functions return true if the validator was added
//    successfully, or false if not: the flag already has a validator,
//    (only one allowed per flag), the 1st arg isn't a flag, etc.
// --------------------------------------------------------------------

bool RegisterFlagValidator(const bool* flag,
                           bool (*validate_fn)(const char*, bool)) {
  return AddFlagValidator(flag, validate_fn);
}
bool RegisterFlagValidator(const int32* flag,
                           bool (*validate_fn)(const char*, int32)) {
  return AddFlagValidator(flag, validate_fn);
}
bool RegisterFlagValidator(const uint32* flag,
                           bool (*validate_fn)(const char*, uint32)) {
  return AddFlagValidator(flag, validate_fn);
}
bool RegisterFlagValidator(const int64* flag,
                           bool (*validate_fn)(const char*, int64)) {
  return AddFlagValidator(flag, validate_fn);
}
bool RegisterFlagValidator(const uint64* flag,
                           bool (*validate_fn)(const char*, uint64)) {
  return AddFlagValidator(flag, validate_fn);
}
bool RegisterFlagValidator(const double* flag,
                           bool (*validate_fn)(const char*, double)) {
  return AddFlagValidator(flag, validate_fn);
}
bool RegisterFlagValidator(const string* flag,
                           bool (*validate_fn)(const char*, const string&)) {
  return AddFlagValidator(flag, validate_fn);
}


// --------------------------------------------------------------------
// ParseCommandLineFlags()
// ParseCommandLineNonHelpFlags()
// HandleCommandLineHelpFlags()
//    This is the main function called from main(), to actually
//    parse the commandline.  It modifies argc and argv as described
//    at the top of gflags.h.  You can also divide this
//    function into two parts, if you want to do work between
//    the parsing of the flags and the printing of any help output.
// --------------------------------------------------------------------

static uint32 ParseCommandLineFlagsInternal(int* argc, char*** argv,
                                            bool remove_flags, bool do_report) {
  SetArgv(*argc, const_cast<const char**>(*argv));    // save it for later

  FlagRegistry* const registry = FlagRegistry::GlobalRegistry();
  CommandLineFlagParser parser(registry);

  // When we parse the commandline flags, we'll handle --flagfile,
  // --tryfromenv, etc. as we see them (since flag-evaluation order
  // may be important).  But sometimes apps set FLAGS_tryfromenv/etc.
  // manually before calling ParseCommandLineFlags.  We want to evaluate
  // those too, as if they were the first flags on the commandline.
  {
    std::lock_guard lock(registry->mutex());
    parser.ProcessFlagfileLocked(FLAGS_flagfile, SET_FLAGS_VALUE);
    // Last arg here indicates whether flag-not-found is a fatal error or not
    parser.ProcessFromenvLocked(FLAGS_fromenv, SET_FLAGS_VALUE, true);
    parser.ProcessFromenvLocked(FLAGS_tryfromenv, SET_FLAGS_VALUE, false);
  }

  // Now get the flags specified on the commandline
  const int r = parser.ParseNewCommandLineFlags(argc, argv, remove_flags);

  if (do_report)
    HandleCommandLineHelpFlags();   // may cause us to exit on --help, etc.

  // See if any of the unset flags fail their validation checks
  parser.ValidateUnmodifiedFlags();

  if (parser.ReportErrors())        // may cause us to exit on illegal flags
    gflags_exitfunc(1);
  return r;
}

uint32 ParseCommandLineFlags(int* argc, char*** argv, bool remove_flags) {
  return ParseCommandLineFlagsInternal(argc, argv, remove_flags, true);
}

uint32 ParseCommandLineNonHelpFlags(int* argc, char*** argv,
                                    bool remove_flags) {
  return ParseCommandLineFlagsInternal(argc, argv, remove_flags, false);
}

// --------------------------------------------------------------------
// AllowCommandLineReparsing()
// ReparseCommandLineNonHelpFlags()
//    This is most useful for shared libraries.  The idea is if
//    a flag is defined in a shared library that is dlopen'ed
//    sometime after main(), you can ParseCommandLineFlags before
//    the dlopen, then ReparseCommandLineNonHelpFlags() after the
//    dlopen, to get the new flags.  But you have to explicitly
//    Allow() it; otherwise, you get the normal default behavior
//    of unrecognized flags calling a fatal error.
// TODO(csilvers): this isn't used.  Just delete it?
// --------------------------------------------------------------------

void AllowCommandLineReparsing() {
  allow_command_line_reparsing = true;
}

void ReparseCommandLineNonHelpFlags() {
  auto args = GetArgvs();
  vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (auto& arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);

  int argc = static_cast<int>(args.size());
  char** data = argv.data();
  ParseCommandLineNonHelpFlags(&argc, &data, false);
}

void ShutDownCommandLineFlags() {
  FlagRegistry::GlobalRegistry()->Clear();
}


} // namespace GFLAGS_NAMESPACE

// Remove the binding before either referenced string is destroyed.
void fLS::StringFlag::Unregister() {
  GFLAGS_NAMESPACE::FlagRegistry::GlobalRegistry()->UnregisterFlag(current_.get());
}
