#include "../common/standard_streams.hpp"
#include "../common/compiler_feature_options.hpp"
#include "../nilcompiler/src/source_target.hpp"
#include "project_format.hpp"
#include "../common/content_digest.hpp"
#include "../common/private_directory.hpp"
#include "../common/sealed_file.hpp"
#include "../common/tool_discovery.hpp"
#include "../nilcompiler/src/rooted_file_publication.hpp"
#include "../nilcompiler/src/secure_workspace_mutation.hpp"
#include "process.hpp"
#include "project_starter.hpp"
#include "toolchain_inputs.hpp"
#include "packages.hpp"
#include "digest_phase.hpp"
#include "guarded_native.hpp"
#include "workspace.hpp"
#include "nil_version.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <system_error>
#include <functional>
#include <memory>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/file.h>
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;
using nilbuild::json;
using nilbuild::workspace_guard;
namespace {
constexpr std::size_t manifest_limit = 1024 * 1024;
struct options {
  nil::detail::compiler_feature_options features;
  std::string command;
  std::optional<std::string> project, sdk, compiler, interpreter, tester, workspace_root, workspace_root_identity;
  std::optional<std::string> source, artifact_directory;
  std::string target = "vm";
  std::optional<ny::source_target> cfg_target;
  std::optional<std::string> format, output, name, entry, filter, timeout, language, debug_directory;
  std::vector<std::string> test_ids;
  std::vector<std::string> generated_test_options;
  std::optional<std::string> replay;
  std::size_t jobs = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
  bool rebuild = false;
  bool no_bundle = false;
  bool general_regs_only = false;
  bool update = false, locked = false;
  bool no_ai = false;
  bool services = false;
  std::vector<std::string> program_arguments;
};
// NIL-0026. An edition fixes what a project's source *means*, so that the
// language can move without changing the meaning of anything already written.
//
// `ORIGINAL_EDITION` is what a manifest with no `edition` field gets, forever.
// That is the whole backward-compatibility guarantee in one constant: every
// project written before editions existed keeps its exact semantics, with no
// edit, for as long as the compiler accepts this value -- which is always.
// Editions are not deprecation; nothing is ever removed.
constexpr const char *ORIGINAL_EDITION = "original";
// Every edition the toolchain understands. An unknown edition is refused
// rather than ignored: a project asking for semantics this compiler does not
// have must not be built as though it had them.
const std::vector<std::string> KNOWN_EDITIONS = {ORIGINAL_EDITION, "2026"};

std::string target_name(ny::source_target target, char separator = '/') {
  return std::string(target.platform) + separator + std::string(target.arch);
}
enum class artifact_kind { loose_nil, bundle, native, object };
struct artifact {
  artifact_kind kind;
  fs::path output;
};

struct project {
  std::optional<ny::source_target> cfg_target;
  bool general_regs_only = false;
  nil::detail::compiler_feature_options features;
  fs::path file, directory, entry, output_directory;
  std::string name;
  std::vector<fs::path> include_paths, references;
  std::vector<nilbuild::packages::package> packages;
  std::string manifest_digest;
  std::optional<fs::path> sdk;
  std::vector<std::string> disabled_rules;
  bool warnings_as_errors = false;
  bool guarded = false;
  std::string edition = ORIGINAL_EDITION;
  // Semantics the edition turns on. Kept as a derived property rather than a
  // manifest field so that one edition cannot mean two things in two projects.
  bool strict_bounds() const { return edition != ORIGINAL_EDITION; }
  fs::path nil_output() const { return output_directory / (name + ".nil"); }
  fs::path vm_output(bool loose = false) const {
    if (guarded || loose) return nil_output();
#ifdef _WIN32
    return output_directory / (name + ".exe");
#else
    return output_directory / name;
#endif
  }
  fs::path native_output() const {
    // The guarded project protocol predates VM bundles. Its Linux callers
    // expect name.nil for the VM and name for a verified native executable.
    if (guarded) return output_directory / name;
#ifdef _WIN32
    return output_directory / (name + ".native.exe");
#else
    return output_directory / (name + ".native");
#endif
  }
  fs::path object_output() const {
    const bool coff = cfg_target->platform == "windows" || cfg_target->platform == "windows-gnu";
    return output_directory / (name + (coff ? ".obj" : ".o"));
  }
  // Locks, dependency digests, tasks and printed paths share the same plan.
  std::vector<artifact> selected_outputs(const options &opts) const {
    if (opts.target == "object") return {{artifact_kind::object, object_output()}};
    std::vector<artifact> selected;
    if (opts.target != "native")
      selected.push_back({opts.no_bundle ? artifact_kind::loose_nil : artifact_kind::bundle,
                          vm_output(opts.no_bundle)});
    if (opts.target != "vm") selected.push_back({artifact_kind::native, native_output()});
    return selected;
  }
  std::vector<fs::path> outputs() const {
    if (cfg_target) return {nil_output(), object_output()};
    if (guarded) return {nil_output(), native_output()};
    return {vm_output(), nil_output(), native_output()};
  }
};
std::string lower(std::string value) {
  for (auto &c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}
bool source_extension(const fs::path &path) {
  const auto ext = lower(path.extension().string());
  return ext == ".ny" || ext == ".matrix" || ext == ".mat" || ext == ".hvb";
}
fs::path absolute(const fs::path &path, const fs::path &base) {
  auto resolved = (path.is_absolute() ? path : base / path).lexically_normal();
  // Match path.resolve semantics, including directory aliases such as ".".
  if (resolved.filename().empty()) resolved = resolved.parent_path();
  return resolved;
}
std::string read_file(const fs::path &file, std::size_t limit) {
  if (!fs::is_regular_file(file)) throw std::runtime_error("expected a regular file: " + file.string());
  std::ifstream input(file, std::ios::binary);
  if (!input) throw std::runtime_error("cannot read file: " + file.string());
  std::string text;
  char buffer[8192];
  while (input.read(buffer, sizeof(buffer)) || input.gcount()) {
    text.append(buffer, static_cast<std::size_t>(input.gcount()));
    if (text.size() > limit) throw std::runtime_error("file exceeds " + std::to_string(limit) + " bytes: " + file.string());
  }
  if (input.bad()) throw std::runtime_error("cannot read file: " + file.string());
  return text;
}
void object_fields(const json &value, std::initializer_list<const char *> keys, const std::string &label) {
  if (value.type != json::kind::object) throw std::runtime_error(label + " must be an object");
  for (const auto &field : value.object) {
    if (std::none_of(keys.begin(), keys.end(), [&](const char *key) { return field.first == key; }))
      throw std::runtime_error("unknown " + label + " field: " + field.first);
  }
}
std::string string_value(const json &value, const std::string &label) {
  if (value.type != json::kind::string || value.text.empty() || value.text.find('\0') != std::string::npos)
    throw std::runtime_error(label + " must be a nonempty string without NUL bytes");
  return value.text;
}
std::vector<std::string> string_list(const json &value, const std::string &label) {
  if (value.type != json::kind::array) throw std::runtime_error(label + " must be an array of strings");
  std::vector<std::string> result;
  for (const auto &item : value.array) result.push_back(string_value(item, label));
  return result;
}
std::string compiler_module_difference(const json &before, const json &after) {
  const auto modules = [](const json &report) {
    std::set<std::string> result;
    if (report.object.count("compilerFiles")) {
      for (const auto &path : string_list(report.at("compilerFiles"), "compilerFiles"))
        result.insert(path);
    }
    return result;
  };
  const auto old_modules = modules(before), new_modules = modules(after);
  std::string result;
  const auto describe = [&](const char *label, const auto &left, const auto &right) {
    std::size_t count = 0;
    for (const auto &path : left) if (!right.count(path)) {
      if (count == 0) result += std::string("; ") + label + ": ";
      if (count < 8) {
        if (count != 0) result += ", ";
        result += nilbuild::dump(json::str(path));
      }
      ++count;
    }
    if (count > 8) result += " (and " + std::to_string(count - 8) + " more)";
  };
  describe("added", new_modules, old_modules);
  describe("removed", old_modules, new_modules);
  if (result.empty()) result = "; module list presence, ordering or duplicate entries changed";
  return result;
}
bool same_path(const fs::path &a, const fs::path &b) {
  if (a == b) return true;
  std::error_code error;
  if (fs::equivalent(a, b, error) && !error) return true;
  error.clear();
  const auto resolved_a = fs::weakly_canonical(a, error);
  if (error) return false;
  const auto resolved_b = fs::weakly_canonical(b, error);
  return !error && resolved_a == resolved_b;
}
void protect_inputs(const project &value) {
  if (value.cfg_target && fs::is_symlink(fs::symlink_status(value.output_directory)))
    throw std::runtime_error("target output directory must not be a symlink: " + value.output_directory.string());
  for (const auto &output : value.outputs()) {
    if (same_path(output, value.file) || same_path(output, value.entry))
      throw std::runtime_error("output would overwrite the project manifest or entry source: " + output.string());
    if (fs::exists(output) && !fs::is_regular_file(fs::symlink_status(output)))
      throw std::runtime_error("output must be a regular file, not a directory or symlink: " + output.string());
  }
}
fs::path state_directory(const fs::path &output) {
  return output.parent_path() / ".nilbuild";
}
fs::path state_path(const fs::path &output) {
  return state_directory(output) / (output.filename().string() + ".nildata");
}
fs::path lock_path(const fs::path &output) {
  return state_directory(output) / (nil::detail::content_digest(fs::weakly_canonical(output).string()) + ".lock");
}
void protect_workspace_output(const project &value, const workspace_guard &workspace, bool native) {
  if (!workspace) return;
  const auto output = native ? value.native_output() : value.vm_output();
  workspace.directory(value.output_directory, "output directory", true);
  workspace.file(output, native ? "native artifact" : "VM artifact", true);
  if (native) return;
  workspace.state(state_directory(output), true);
  workspace.state(state_path(output), false);
  workspace.state(lock_path(output), false);
}
void recheck_workspace_inputs(const project &value, const options &opts, const workspace_guard &workspace) {
  if (!workspace) return;
  workspace.file(value.file, "project manifest");
  workspace.file(value.entry, "project entry");
  for (const auto &include : value.include_paths) workspace.directory(include, "include directory", true);
  if (value.sdk && !opts.sdk) workspace.directory(*value.sdk, "manifest SDK directory", true);
}
project load_project(const fs::path &file, const options &opts, const fs::path &caller,
                     const workspace_guard &workspace = {}) {
  workspace.file(file, "project manifest");
  const auto contents = read_file(file, manifest_limit);
  const auto data = nilbuild::parse_project_document(contents, file);
  object_fields(data, {"schema", "name", "entry", "includePaths", "sdkPath", "outputDirectory", "analysis", "projectReferences", "edition", "dependencies"}, "project");
  if (string_value(data.at("schema"), "schema") != "nil.project.v1")
    throw std::runtime_error("project schema must be 'nil.project.v1'");
  project result;
  result.features = opts.features;
  result.guarded = static_cast<bool>(workspace);
  result.file = file; result.directory = file.parent_path();
  result.manifest_digest = nil::detail::content_digest(contents);
  if (data.object.count("projectReferences")) {
    for (const auto &reference : string_list(data.at("projectReferences"), "projectReferences")) {
      const auto resolved = absolute(reference, result.directory);
      workspace.file(resolved, "project reference");
      if (std::any_of(result.references.begin(), result.references.end(), [&](const fs::path &p) { return same_path(p, resolved); }))
        throw std::runtime_error("projectReferences must contain distinct manifest paths");
      result.references.push_back(resolved);
    }
  }
  result.name = string_value(data.at("name"), "name");
  const auto letter_or_digit = [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
  };
  if (result.name.size() > 128 || !letter_or_digit(result.name.front()) ||
      std::any_of(result.name.begin(), result.name.end(), [&](unsigned char c) {
        return !letter_or_digit(c) && c != '.' && c != '_' && c != '-';
      }) || source_extension(result.name))
    throw std::runtime_error("project name must start with an ASCII letter or digit and contain only letters, digits, '.', '_' or '-' (maximum 128 bytes, no source extension)");
  result.entry = absolute(string_value(data.at("entry"), "entry"), result.directory);
  if (!source_extension(result.entry)) throw std::runtime_error("entry must be a Ny (.ny), Matrix (.matrix, .mat) or Hivemind (.hvb) source file");
  workspace.file(result.entry, "project entry");
  result.include_paths.push_back(result.directory);
  if (data.object.count("includePaths")) {
    for (const auto &path : string_list(data.at("includePaths"), "includePaths")) {
      const auto resolved = absolute(path, result.directory);
      workspace.directory(resolved, "include directory", true);
      if (std::find(result.include_paths.begin(), result.include_paths.end(), resolved) == result.include_paths.end())
        result.include_paths.push_back(resolved);
    }
  }
  // Package import roots follow the project's own, so a project module always
  // wins over a package module of the same name.
  if (data.object.count("dependencies") && opts.command != "convert") {
    // Resolving a package may contact a remote, access the user cache and
    // write a lock file. A workspace grant covers none of those operations.
    if (workspace && !data.at("dependencies").array.empty())
      throw std::runtime_error("workspace guard: package resolution requires an ordinary project build");
    const auto requests = nilbuild::packages::parse_requests(data.at("dependencies"), "dependencies",
                                                            result.directory, true, result.name);
    auto resolved = nilbuild::packages::resolve(requests, result.directory, caller,
                                                opts.update, opts.locked);
    for (auto &package : resolved.packages) {
      for (const auto &root : package.import_roots)
        if (std::find(result.include_paths.begin(), result.include_paths.end(), root) == result.include_paths.end())
          result.include_paths.push_back(root);
      result.packages.push_back(std::move(package));
    }
  }
  if (data.object.count("edition")) {
    result.edition = string_value(data.at("edition"), "edition");
    if (std::find(KNOWN_EDITIONS.begin(), KNOWN_EDITIONS.end(), result.edition) == KNOWN_EDITIONS.end()) {
      std::string known;
      for (const auto &candidate : KNOWN_EDITIONS) known += (known.empty() ? "" : ", ") + candidate;
      throw std::runtime_error("unknown edition '" + result.edition +
                               "'; this toolchain understands: " + known +
                               ". Omit the field for the original edition.");
    }
  }
  if (data.object.count("sdkPath")) result.sdk = absolute(string_value(data.at("sdkPath"), "sdkPath"), result.directory);
  if (opts.sdk) result.sdk = absolute(*opts.sdk, caller);
  else if (result.sdk) workspace.directory(*result.sdk, "manifest SDK directory", true);
  result.output_directory = absolute(data.object.count("outputDirectory") ?
      string_value(data.at("outputDirectory"), "outputDirectory") : "build", result.directory);
  if (opts.cfg_target) {
    result.cfg_target = opts.cfg_target;
    result.general_regs_only = opts.general_regs_only;
    result.output_directory /= target_name(*opts.cfg_target, '-');
  }
  if (data.object.count("analysis")) {
    const auto &analysis = data.at("analysis");
    object_fields(analysis, {"disabledRules", "warningsAsErrors"}, "analysis");
    if (analysis.object.count("disabledRules")) {
      result.disabled_rules = string_list(analysis.at("disabledRules"), "analysis.disabledRules");
      std::set<std::string> seen;
      for (const auto &code : result.disabled_rules) {
        if (code.size() != 7 || code.substr(0, 3) != "NIL" ||
            std::any_of(code.begin() + 3, code.end(), [](char c) { return c < '0' || c > '9'; }) ||
            !seen.insert(code).second)
          throw std::runtime_error("analysis.disabledRules must contain distinct NIL rule codes (for example NIL1001)");
      }
    }
    if (analysis.object.count("warningsAsErrors")) {
      const auto &flag = analysis.at("warningsAsErrors");
      if (flag.type != json::kind::boolean) throw std::runtime_error("analysis.warningsAsErrors must be boolean");
      result.warnings_as_errors = flag.boolean;
    }
  }
  protect_workspace_output(result, workspace, opts.target == "native");
  protect_inputs(result);
  return result;
}
json describe(const project &value) {
  auto result = json::map();
  result.object["schema"] = json::str("nil.project.description.v1");
  for (const auto &field : std::vector<std::pair<std::string, std::string>>{
      {"projectFile", value.file.string()}, {"projectDirectory", value.directory.string()},
      {"name", value.name}, {"entry", value.entry.string()}, {"edition", value.edition},
      {"outputDirectory", value.output_directory.string()},
      {"vmOutput", value.vm_output().string()}, {"nilOutput", value.nil_output().string()},
      {"nativeOutput", value.native_output().string()}})
    result.object[field.first] = json::str(field.second);
  result.object["includePaths"] = json::list();
  for (const auto &path : value.include_paths) result.object["includePaths"].array.push_back(json::str(path.string()));
  result.object["sdkPath"] = value.sdk ? json::str(value.sdk->string()) : json{};
  auto analysis = json::map();
  analysis.object["disabledRules"] = json::list();
  for (const auto &code : value.disabled_rules) analysis.object["disabledRules"].array.push_back(json::str(code));
  analysis.object["warningsAsErrors"] = json::flag(value.warnings_as_errors);
  result.object["analysis"] = std::move(analysis);
  if (!value.packages.empty()) {
    result.object["packages"] = json::list();
    for (const auto &package : value.packages) {
      auto entry = json::map();
      entry.object["name"] = json::str(package.name);
      entry.object["commit"] = json::str(package.commit);
      entry.object["digest"] = json::str(package.digest);
      entry.object["directory"] = json::str(package.directory.string());
      result.object["packages"].array.push_back(std::move(entry));
    }
  }
  if (!value.references.empty()) {
    result.object["projectReferences"] = json::list();
    for (const auto &reference : value.references) result.object["projectReferences"].array.push_back(json::str(reference.string()));
  }
  return result;
}
void usage() {
  std::cout << "NIL project driver\n\n"
      "Usage: nilbuild <init|convert|describe|check|build|debug-build|run|test|fetch> [options] [-- program arguments]\n"
      "  --project FILE       Manifest (nearest nil.project.nildata, .json, .yaml or .yml)\n"
      "  --source FILE        Check, build, debug-build or run a file without a manifest (guarded VM only)\n"
      "  --artifact-directory DIR  Output directory for --source builds (default: build under the workspace)\n"
      "  --workspace-root DIR Guard project paths on Linux (init, describe, check, VM build/debug-build/run or native project build/run)\n"
      "  --workspace-root-identity VALUE  Require the previously inspected workspace identity\n"
      "  --target vm|native|all|object  Backend (default: vm bundle; all builds VM and native)\n"
      "  --cfg-target=OS/ARCH  Select source for check, build --no-bundle, or build --target object\n"
      "                         Object builds require an explicit target and stop before linking.\n"
      "  --general-regs-only  Use only general-purpose registers for anomalous/x86_64 object builds\n"
      "  --no-bundle          Emit loose NIL for VM build/run (automatic in a workspace)\n"
      "  --jobs N, -j N       Concurrent compiler processes/test cases, 1..64 (default: up to 4)\n"
      "  --rebuild            Ignore cached artifacts for this build/debug-build/run\n"
      "  --debug-directory DIR  Existing owner-only output directory for guarded debug-build\n"
      "  --update             Resolve every package again, ignoring nil.lock.nildata (fetch only)\n"
      "  --locked             Fail instead of changing nil.lock.nildata\n"
      "  --sdk PATH           Override manifest SDK, relative to caller directory\n"
      "  --compiler PATH      Override nilcompiler executable\n"
      "  --interpreter PATH   Interpreter stub for bundles, or runner for loose NIL/tests\n"
      "  --no-ai              Disable the interpreter's AI control server (VM run only)\n"
      "  --tester PATH        Override niltest executable (test only)\n"
      "  --filter TEXT        Test id/name/suite substring (test only)\n"
      "  --test-id ID         Exact test id, repeatable (test only)\n"
      "  --seed N             Seed for generated inputs (test only)\n"
      "  --trials N           Inputs per generated test (test only)\n"
      "  --no-shrink          Keep the original counterexample (test only)\n"
      "  --clock-ms N         Fix test wall time in Unix milliseconds (test only)\n"
      "  --provider NAME      Select a test provider (test only, repeatable)\n"
      "  --services           Show service call paths for each test (test only)\n"
      "  --replay TOKEN       Repeat a recorded input, target, clock and providers (test only)\n"
      "  --timeout SECONDS    Per-test deadline (test only, default 30)\n"
      "  --format human|json|nildata  Test report serialization\n"
      "  --format nildata|json|yaml  init/convert/describe/check serialization\n"
      "  --output FILE        Destination for convert (default: nil.project.nildata)\n"
      "  --name NAME          init project name (default: hello)\n"
      "  --entry FILE         init .ny, .matrix, .mat or .hvb entrypoint (default: src/main.matrix)\n"
      "  --language ny|matrix|mixed  Create a starter directory with guarded init\n"
      "  --help               Show help\n"
      "  --version            Show product version\n\n"
      "Language features for check, build, run and test:\n"
      << nil::detail::compiler_feature_help << '\n' <<
      "New project files and build state use NILData. JSON/YAML project formats\n"
      "remain available for compatibility. Builds always analyze current inputs;\n"
      "unchanged artifacts skip compilation. Project references build first.\n"
      "Packages listed under dependencies are downloaded with git into the\n"
      "package cache (NIL_PACKAGE_CACHE) and locked in nil.lock.nildata.\n"
      "Compiler children are limited to 300 seconds and 16 MiB of output each.\n";
}
options parse_options(int argc, char **argv) {
  options result;
  if (argc < 2) throw std::runtime_error("expected a command; use --help");
  result.command = argv[1];
  const std::set<std::string> commands{"init", "convert", "describe", "check", "build", "debug-build", "run", "test", "fetch"};
  if (!commands.count(result.command)) throw std::runtime_error("unknown command: " + result.command);
  std::set<std::string> seen;
  for (int i = 2; i < argc; ++i) {
    std::string option = argv[i];
    if (option == "--") {
      if (result.command != "run") throw std::runtime_error("program arguments require run");
      while (++i < argc) result.program_arguments.push_back(argv[i]);
      break;
    }
    if (option.rfind("--cfg-target=", 0) == 0) {
      if (result.cfg_target || !(result.cfg_target = ny::parse_source_target(option.substr(13))))
        throw std::runtime_error("supply one --cfg-target=OS/ARCH, for example macos/arm64");
      continue;
    }
    if (result.features.parse(option)) {
      if (result.command != "check" && result.command != "build" &&
          result.command != "debug-build" && result.command != "run" && result.command != "test")
        throw std::runtime_error(option + " requires check, build, run or test, or a guarded debug-build");
      continue;
    }
    if (option == "-j") option = "--jobs";
    if (!seen.insert(option).second && option != "--test-id" && option != "--provider")
      throw std::runtime_error("duplicate option: " + option);
    if (option == "--rebuild") { result.rebuild = true; continue; }
    if (option == "--no-bundle") { result.no_bundle = true; continue; }
    if (option == "--general-regs-only") { result.general_regs_only = true; continue; }
    if (option == "--update") { result.update = true; continue; }
    if (option == "--locked") { result.locked = true; continue; }
    if (option == "--no-ai") { result.no_ai = true; continue; }
    if (option == "--no-shrink" || option == "--seed" || option == "--trials" ||
        option == "--clock-ms" || option == "--provider" || option == "--services" || option == "--replay") {
      if (result.command != "test") throw std::runtime_error(option + " requires test");
      if (option == "--services") result.services = true;
      else if (option == "--no-shrink") result.generated_test_options.push_back(option);
      else {
        if (++i >= argc || !*argv[i]) throw std::runtime_error("missing value for " + option);
        if (option == "--replay") result.replay = argv[i];
        else result.generated_test_options.insert(result.generated_test_options.end(), {option, argv[i]});
      }
      continue;
    }
    const std::set<std::string> flags{"--project", "--source", "--artifact-directory", "--workspace-root", "--workspace-root-identity", "--sdk", "--compiler", "--interpreter", "--target", "--format", "--jobs", "--output", "--name", "--entry", "--language", "--debug-directory", "--tester", "--filter", "--test-id", "--timeout"};
    if (!flags.count(option)) throw std::runtime_error("unknown option: " + option);
    if (++i >= argc || std::string(argv[i]).empty()) throw std::runtime_error("missing value for " + option);
    const std::string value = argv[i];
    if (option == "--project") result.project = value;
    else if (option == "--source") result.source = value;
    else if (option == "--artifact-directory") result.artifact_directory = value;
    else if (option == "--workspace-root") result.workspace_root = value;
    else if (option == "--workspace-root-identity") result.workspace_root_identity = value;
    else if (option == "--sdk") result.sdk = value;
    else if (option == "--compiler") result.compiler = value;
    else if (option == "--interpreter") result.interpreter = value;
    else if (option == "--tester") result.tester = value;
    else if (option == "--filter") result.filter = value;
    else if (option == "--timeout") result.timeout = value;
    else if (option == "--test-id") result.test_ids.push_back(value);
    else if (option == "--output") result.output = value;
    else if (option == "--name") result.name = value;
    else if (option == "--entry") result.entry = value;
    else if (option == "--language") result.language = value;
    else if (option == "--debug-directory") result.debug_directory = value;
    else if (option == "--target") {
      if (value != "vm" && value != "native" && value != "all" && value != "object")
        throw std::runtime_error("target must be vm, native, all or object");
      result.target = value;
    } else if (option == "--jobs") {
      if (value.size() > 2 || value.find_first_not_of("0123456789") != std::string::npos || std::stoi(value) < 1 || std::stoi(value) > 64)
        throw std::runtime_error("jobs must be an integer from 1 to 64");
      result.jobs = std::stoul(value);
    } else {
      if (result.command == "test") {
        if (value != "human" && value != "json" && value != "nildata") throw std::runtime_error("test format must be human, json or nildata");
      } else if (value != "nildata" && value != "json" && value != "yaml") throw std::runtime_error("format must be nildata, json or yaml");
      result.format = value;
    }
  }
  if (result.general_regs_only && (result.command != "build" || result.target != "object" ||
      !result.cfg_target || result.cfg_target->platform != "anomalous" || result.cfg_target->arch != "x86_64"))
    throw std::runtime_error("--general-regs-only requires build --target object --cfg-target=anomalous/x86_64");
  if (result.target == "object" && (!result.cfg_target || result.command != "build" || result.no_bundle))
    throw std::runtime_error("--target object requires build --cfg-target=OS/ARCH without --no-bundle");
  if (result.cfg_target) {
    const bool checking = result.command == "check" && !seen.count("--target");
    const bool emitting = result.command == "build" &&
        (result.target == "object" || (result.target == "vm" && result.no_bundle));
    if ((!checking && !emitting) || result.workspace_root || result.workspace_root_identity ||
        result.source || result.interpreter)
      throw std::runtime_error("--cfg-target requires an ordinary project check, build --no-bundle or build --target object without --interpreter");
  }
  const bool debugging = result.command == "debug-build";
  const bool building = result.command == "build" || result.command == "run" || debugging;
  if (result.source && (result.project || !result.workspace_root || !result.workspace_root_identity ||
      result.target != "vm" || (result.command != "check" && !building)))
    throw std::runtime_error("--source requires check, build, debug-build or run with --workspace-root and --workspace-root-identity for the VM target, without --project");
  if (result.artifact_directory && (!result.source || !building || debugging))
    throw std::runtime_error("--artifact-directory requires build or run with --source");
  if (result.no_bundle && (!building || debugging || result.target == "native"))
    throw std::runtime_error("--no-bundle requires build or run with a VM target");
  if (result.format && result.command == "fetch") throw std::runtime_error("--format does not apply to fetch");
  if (result.format && building) throw std::runtime_error("--format requires init, convert, describe or check");
  if (result.rebuild && !building) throw std::runtime_error("--rebuild requires build, debug-build or run");
  if (seen.count("--jobs") && !building && result.command != "test") throw std::runtime_error("--jobs requires build, debug-build, run or test");
  if (result.target == "all" && result.command != "build" && result.command != "test") throw std::runtime_error("--target all requires build or test");
  if (result.no_ai && (result.command != "run" || result.target != "vm"))
    throw std::runtime_error("--no-ai requires run --target vm");
  if ((result.tester || result.filter || result.timeout || !result.test_ids.empty()) && result.command != "test")
    throw std::runtime_error("--tester, --filter, --test-id and --timeout require test");
  if (result.replay && (seen.count("--target") || result.filter || !result.test_ids.empty() ||
                        !result.generated_test_options.empty()))
    throw std::runtime_error("--replay supplies the test, inputs, target, clock and providers");
  if ((result.name || result.entry) && result.command != "init") throw std::runtime_error("--name and --entry require init");
  if (result.update && result.command != "fetch") throw std::runtime_error("--update requires fetch");
  if (result.update && result.locked) throw std::runtime_error("--update and --locked cannot be combined");
  if (result.locked && (result.command == "init" || result.command == "convert"))
    throw std::runtime_error("--locked does not apply to init or convert");
  if (result.output && result.command != "convert") throw std::runtime_error("--output requires convert");
  if (result.debug_directory && !debugging) throw std::runtime_error("--debug-directory requires debug-build");
  if (debugging && (!result.debug_directory || !result.workspace_root || !result.workspace_root_identity || result.target != "vm"))
    throw std::runtime_error("debug-build requires --debug-directory, --workspace-root and --workspace-root-identity with the VM target");
  const bool guarded_init = result.command == "init" && result.workspace_root.has_value();
  if (result.language && !guarded_init)
    throw std::runtime_error("--language requires init --workspace-root");
  if (guarded_init) {
    if (!result.workspace_root_identity || !result.name || !result.language || result.format != "json")
      throw std::runtime_error("guarded init requires --workspace-root-identity, --name, --language and --format json");
    if (result.project || result.entry || result.sdk || result.compiler || result.interpreter || seen.count("--target"))
      throw std::runtime_error("guarded init uses the selected parent, starter language and project name");
  }
  if (result.workspace_root) {
    const bool guarded_native = result.target == "native" && result.workspace_root_identity &&
        (result.command == "build" || result.command == "run");
    const bool guarded_vm = result.target == "vm" &&
        (result.command == "describe" || result.command == "check" || building || guarded_init);
    if (guarded_vm) result.no_bundle = true;
    if (!guarded_native && !guarded_vm)
      throw std::runtime_error("--workspace-root requires a guarded VM action or native project build/run with --workspace-root-identity");
  }
  return result;
}
fs::path discover_project(const options &opts, const fs::path &caller, const workspace_guard &workspace) {
  if (opts.project) return absolute(*opts.project, caller);
  workspace.directory(caller, "project discovery directory");
  auto directory = caller;
  for (;;) {
    for (const auto *name : {"nil.project.nildata", "nil.project.json", "nil.project.yaml", "nil.project.yml"}) {
      const auto candidate = directory / name;
      if (workspace ? fs::exists(fs::symlink_status(candidate)) : fs::exists(candidate)) return candidate;
    }
    if (directory == workspace.root() || directory.parent_path() == directory) break;
    directory = directory.parent_path();
  }
  throw std::runtime_error("no nil.project.nildata (or legacy JSON/YAML project) found; use --project FILE");
}
bool executable(const fs::path &path) {
  return nil::detail::is_executable_file(path);
}
std::optional<fs::path> search_path(const std::string &name, const fs::path &caller) {
  return nil::detail::executable_on_path(name, caller);
}
fs::path tool_path(const std::string &name, const std::optional<std::string> &override,
                   const fs::path &self, const fs::path &caller) {
  if (override) {
    if (fs::path(*override).has_parent_path()) {
      if (const auto candidate = nil::detail::executable_candidate(absolute(*override, caller)))
        return *candidate;
    } else if (const auto found = search_path(*override, caller)) return *found;
    throw std::runtime_error("cannot execute specified " + name + ": " + *override);
  }
  if (const auto sibling = nil::detail::executable_candidate(self.parent_path() / name))
    return *sibling;
  if (const auto found = search_path(name, caller)) return *found;
  throw std::runtime_error("cannot find " + name + "; install it beside nilbuild or use --" +
      (name == "nilcompiler" ? "compiler" : name == "niltest" ? "tester" : "interpreter") + " PATH");
}
fs::path self_path(const char *argument, const fs::path &caller) {
  return nil::detail::running_executable_path(argument, caller);
}
void add_project_arguments(std::vector<std::string> &args, const project &value) {
  value.features.append_to(args);
  if (value.cfg_target) args.push_back("--cfg-target=" + target_name(*value.cfg_target));
  if (value.sdk) { args.push_back("--sdk-path"); args.push_back(value.sdk->string()); }
  for (const auto &root : value.include_paths) { args.push_back("-I"); args.push_back(root.string()); }
}
std::string diagnostic_location(const json &diagnostic, const fs::path &fallback) {
  const auto &path = diagnostic.at("path");
  const std::string file = path.type == json::kind::string ? path.text : fallback.string();
  const auto &offset = diagnostic.at("start");
  if (offset.type != json::kind::number) return file;
  // An HVB payload can contain arbitrary bytes, including line feeds.
  if (lower(fs::path(file).extension().string()) == ".hvb")
    return file + ":byte " + offset.text;
  try {
    const auto contents = read_file(file, 16 * 1024 * 1024);
    const auto start = std::min<std::size_t>(std::stoull(offset.text), contents.size());
    std::size_t line = 1, column = 1;
    for (std::size_t i = 0; i < start; ++i) {
      if (contents[i] == '\n') { ++line; column = 1; }
      else {
        const auto byte = static_cast<unsigned char>(contents[i]);
        if ((byte & 0xc0) != 0x80) column += byte >= 0xf0 ? 2 : 1;
      }
    }
    return file + ":" + std::to_string(line) + ":" + std::to_string(column);
  } catch (...) { return file; }
}
std::vector<std::string> analysis_arguments(const project &value, const fs::path &compiler) {
  std::vector<std::string> args{compiler.string(), "--analyze"};
  add_project_arguments(args, value);
  for (const auto &code : value.disabled_rules) { args.push_back("--disable-rule"); args.push_back(code); }
  if (value.warnings_as_errors) args.push_back("--warnings-as-errors");
  args.push_back(value.entry.string());
  return args;
}
json validated_analysis_report(const std::string &output) {
  auto report = nilbuild::json_parser(output).parse();
  if (report.at("schema").type != json::kind::string || report.at("schema").text != "nil.analysis.v1" ||
      report.at("success").type != json::kind::boolean || report.at("diagnostics").type != json::kind::array)
    throw std::runtime_error("compiler returned an invalid nil.analysis.v1 report");
  return report;
}
int analysis_result(const project &value, const nilbuild::process_result &result,
                    const std::optional<std::string> &format, json &report, bool reference = false) {
  if (!result.error.empty()) std::cerr << result.error;
  if (result.cancelled) return result.status;
  if (result.output.empty()) {
    if (result.status == 0) throw std::runtime_error("compiler returned no analysis report");
    return result.status;
  }
  report = validated_analysis_report(result.output);
  if (format) {
    // Emit one machine-readable report, even when checking a project graph.
    if (!reference || result.status != 0 || !report.at("success").boolean)
      std::cout << (*format == "json" ? result.output : nilbuild::serialize_project_document(report, *format));
  } else for (const auto &diagnostic : report.at("diagnostics").array) {
    std::cerr << diagnostic_location(diagnostic, value.entry) << ": "
        << diagnostic.at("severity").text << ' ' << diagnostic.at("code").text << ": "
        << diagnostic.at("message").text << '\n';
    if (diagnostic.at("hint").type == json::kind::string && !diagnostic.at("hint").text.empty())
      std::cerr << "  " << diagnostic.at("hint").text << '\n';
  }
  return result.status != 0 ? result.status : report.at("success").boolean ? 0 : 1;
}
int check(const project &value, const fs::path &compiler, const options &opts,
          const workspace_guard &workspace, bool reference = false) {
  recheck_workspace_inputs(value, opts, workspace);
  const auto checked = nilbuild::execute(analysis_arguments(value, compiler), value.directory);
  workspace.verify_root();
  json report;
  return analysis_result(value, checked, opts.format, report, reference);
}
class staging_directory {
public:
  fs::path path;
  explicit staging_directory(const fs::path &parent)
      : path(nil::detail::create_private_directory(parent, ".nilbuild-")) {}
  ~staging_directory() { std::error_code error; fs::remove_all(path, error); }
};
bool within_directory(const fs::path &path, const fs::path &directory) {
  const auto within = [](const fs::path &candidate, const fs::path &root) {
    const auto relative = candidate.lexically_normal().lexically_relative(root.lexically_normal());
    return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
  };
  return within(fs::absolute(path), fs::absolute(directory)) ||
      within(fs::weakly_canonical(path), fs::weakly_canonical(directory));
}
void protect_metadata_input(const fs::path &input, const std::vector<project> &projects) {
  for (const auto &value : projects) {
    if (within_directory(input, value.output_directory / ".nilbuild") ||
        (value.cfg_target && within_directory(input, value.output_directory.parent_path() / ".nilbuild")))
      throw std::runtime_error("project inputs and artifacts must stay outside the reserved .nilbuild state directory: " + input.string());
  }
}
// Build graph nodes are whole programs: a reference establishes build order,
// while normal include paths continue to define language import resolution.
struct project_graph {
  std::vector<project> projects;
  std::vector<std::vector<std::size_t>> dependencies;
  std::vector<std::size_t> check_order;
};
project_graph load_graph(const project &root, const options &opts, const fs::path &caller,
                         const workspace_guard &workspace) {
  project_graph graph;
  std::map<std::string, std::size_t> indices;
  std::set<std::string> visiting;
  std::function<std::size_t(const project &)> visit = [&](const project &value) {
    const auto identity = fs::canonical(value.file).string();
    if (visiting.count(identity)) throw std::runtime_error("project reference cycle at " + value.file.string());
    if (indices.count(identity)) return indices.at(identity);
    if (indices.size() >= 256) throw std::runtime_error("project graph exceeds 256 projects");
    visiting.insert(identity);
    const auto index = graph.projects.size();
    indices[identity] = index;
    graph.projects.push_back(value);
    graph.dependencies.emplace_back();
    std::vector<std::size_t> dependencies;
    for (const auto &reference : value.references) dependencies.push_back(visit(load_project(reference, opts, caller, workspace)));
    graph.dependencies[index] = std::move(dependencies);
    graph.check_order.push_back(index);
    visiting.erase(identity);
    return index;
  };
  visit(root);
  std::vector<fs::path> outputs;
  for (const auto &value : graph.projects) {
    protect_metadata_input(value.file, graph.projects);
    protect_metadata_input(value.entry, graph.projects);
    for (const auto &output : value.outputs()) {
      protect_metadata_input(output, graph.projects);
      for (const auto &previous : outputs) if (same_path(previous, output))
        throw std::runtime_error("projects share an output: " + output.string());
      for (const auto &other : graph.projects)
        if (same_path(output, other.file) || same_path(output, other.entry))
          throw std::runtime_error("output would overwrite a project input: " + output.string());
      outputs.push_back(output);
    }
  }
  return graph;
}
void write_new(const fs::path &path, const std::string &text) {
#ifdef _WIN32
  // CREATE_NEW is O_CREAT|O_EXCL: the call fails rather than opening a file
  // that already exists, so this cannot overwrite a project a user has.
  // FILE_FLAG_WRITE_THROUGH matches the POSIX path's habit of not leaving a
  // half-written manifest behind a reported success.
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                            nullptr);
  if (file == INVALID_HANDLE_VALUE)
    throw std::runtime_error("cannot create new file (destination must not exist): " + path.string());
  std::size_t position = 0;
  while (position < text.size()) {
    const auto remaining = text.size() - position;
    const DWORD request = static_cast<DWORD>(
        remaining > 1u << 20 ? 1u << 20 : remaining);
    DWORD written = 0;
    if (!WriteFile(file, text.data() + position, request, &written, nullptr) ||
        written == 0) {
      CloseHandle(file);
      std::error_code ignored;
      fs::remove(path, ignored);
      throw std::runtime_error("cannot write " + path.string());
    }
    position += written;
  }
  if (!CloseHandle(file)) {
    std::error_code ignored;
    fs::remove(path, ignored);
    throw std::runtime_error("cannot close " + path.string());
  }
#else
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
  if (fd < 0) throw std::runtime_error("cannot create new file (destination must not exist): " + path.string());
  std::size_t position = 0;
  while (position < text.size()) {
    const auto written = write(fd, text.data() + position, text.size() - position);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) { close(fd); fs::remove(path); throw std::runtime_error("cannot write " + path.string()); }
    position += static_cast<std::size_t>(written);
  }
  if (close(fd) != 0) { fs::remove(path); throw std::runtime_error("cannot close " + path.string()); }
#endif
}
std::string destination_format(const options &opts, const fs::path &path) {
  const auto format = nilbuild::project_document_format(path);
  if (opts.format && *opts.format != format) throw std::runtime_error("destination suffix must match --format");
  return format;
}
int create_project(const options &opts, const fs::path &caller) {
  const auto format = opts.format.value_or("nildata");
  const auto path = absolute(opts.project.value_or("nil.project." + format), caller);
  const auto selected = destination_format(opts, path);
  auto data = nilbuild::starter_manifest(opts.name.value_or("hello"), opts.entry.value_or("src/main.matrix"), "src", "build");
  if (opts.sdk) data.object["sdkPath"] = json::str(absolute(*opts.sdk, caller).lexically_relative(path.parent_path()).generic_string());
  // Validate in a private sibling directory before creating the destination.
  staging_directory stage(path.parent_path());
  const auto temporary = stage.path / path.filename();
  write_new(temporary, nilbuild::serialize_project_document(data, selected));
  load_project(temporary, options{}, caller);
  write_new(path, nilbuild::serialize_project_document(data, selected));
  if (selected != "nildata") std::cerr << "nilbuild: legacy project format; NILData is preferred for new projects\n";
  std::cout << path.string() << '\n';
  return 0;
}
struct build_cancelled { int status; };
void check_cancelled() {
  if (nilbuild::pending_signal) throw build_cancelled{128 + nilbuild::pending_signal};
}

int create_guarded_project(const options &opts, const workspace_guard &workspace) {
#ifdef __linux__
  auto starter = nilbuild::project_starter(*opts.name, *opts.language);
  const auto root = (workspace.root() / *opts.name).string();
  nilbuild::cancellation_scope cancellation;
  const auto created = ny::detail::workspace::create_verified_rooted_tree(
      workspace.root().string(), *opts.workspace_root_identity, *opts.name, starter.files,
      [&] { workspace.verify_root(); check_cancelled(); });
  if (!created.error.empty()) throw std::runtime_error(created.error);
  auto result = json::map();
  result.object["schema"] = json::str("nil.project.created.v1");
  result.object["root"] = json::str(root);
  result.object["entry"] = json::str(std::move(starter.entry));
  result.object["identity"] = json::str(created.identity);
  std::cout << nilbuild::serialize_project_document(result, "json");
  return 0;
#else
  (void)opts;
  (void)workspace;
  throw std::runtime_error("guarded init is currently available on Linux");
#endif
}

int convert_project(const project &value, const options &opts, const fs::path &caller) {
  const auto format = opts.format.value_or("nildata");
  const auto output = opts.output ? absolute(*opts.output, caller) : value.directory / ("nil.project." + format);
  const auto selected = destination_format(opts, output);
  if (same_path(output, value.vm_output()) || same_path(output, value.nil_output()) ||
      same_path(output, value.native_output()) || same_path(output, value.entry))
    throw std::runtime_error("converted manifest would overwrite a project source or artifact: " + output.string());
  if (output.parent_path() != value.directory)
    throw std::runtime_error("format conversion must stay in the project directory to preserve import lookup and working directory");
  const auto contents = read_file(value.file, manifest_limit);
  if (nil::detail::content_digest(contents) != value.manifest_digest) throw std::runtime_error("project changed during conversion; retry");
  auto data = nilbuild::parse_project_document(contents, value.file);
  write_new(output, nilbuild::serialize_project_document(data, selected));
  if (selected != "nildata") std::cerr << "nilbuild: legacy project format; NILData is preferred for new projects\n";
  std::cout << output.string() << '\n';
  return 0;
}
class output_locks {
#ifdef _WIN32
  std::vector<HANDLE> handles;
#else
  std::vector<int> descriptors;
#endif
public:
  ~output_locks() {
#ifdef _WIN32
    // Closing the handle releases the lock range with it.
    for (HANDLE handle : handles) CloseHandle(handle);
#else
    for (int fd : descriptors) close(fd);
#endif
  }
  void acquire(const fs::path &output) {
    const auto directory = state_directory(output);
    fs::create_directories(output.parent_path());
    if (fs::exists(directory) && !fs::is_directory(fs::symlink_status(directory)))
      throw std::runtime_error("build state directory must not be a symlink: " + directory.string());
    fs::create_directory(directory);
    const auto lock = lock_path(output);
#ifdef _WIN32
    // FILE_FLAG_OPEN_REPARSE_POINT is O_NOFOLLOW: a lock path replaced by a
    // symlink or junction must not redirect the lock somewhere else. The
    // reparse point then opens as itself and is rejected below for not being
    // a regular file, exactly as the POSIX path rejects a non-S_ISREG fd.
    HANDLE handle = CreateFileW(
        lock.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
      throw std::runtime_error("cannot open build lock: " + lock.string());
    BY_HANDLE_FILE_INFORMATION information{};
    OVERLAPPED range{};
    // LOCKFILE_FAIL_IMMEDIATELY is flock's LOCK_NB: a lock already held by
    // another build is reported, never waited on.
    if (!GetFileInformationByHandle(handle, &information) ||
        (information.dwFileAttributes &
         (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
        !LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, 1, 0, &range)) {
      CloseHandle(handle);
      throw std::runtime_error("output is in use by another build or has an invalid lock: " + output.string());
    }
    handles.push_back(handle);
#else
    const int fd = open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0666);
    if (fd < 0) throw std::runtime_error("cannot open build lock: " + lock.string());
    struct stat metadata{};
    if (fstat(fd, &metadata) || !S_ISREG(metadata.st_mode) || flock(fd, LOCK_EX | LOCK_NB)) {
      close(fd); throw std::runtime_error("output is in use by another build or has an invalid lock: " + output.string());
    }
    descriptors.push_back(fd);
#endif
  }
};
using input_map = std::map<std::string, std::string>;
std::string checked_digest(const fs::path &path) {
  return nil::detail::file_digest(path, check_cancelled);
}
void add_input(input_map &inputs, const fs::path &path, nilbuild::digest_phase *phase = nullptr) {
  inputs[fs::absolute(path).lexically_normal().string()] = phase ? phase->read(path, checked_digest) : checked_digest(path);
  check_cancelled();
}
void verify_inputs(const input_map &inputs, nilbuild::digest_phase *phase = nullptr,
                    const nilbuild::digest_phase *shared = nullptr) {
  for (const auto &[path, digest] : inputs) {
    check_cancelled();
    const auto current = phase && shared && shared->contains(path) ? phase->read(path, checked_digest) : checked_digest(path);
    if (current != digest)
      throw std::runtime_error("build input changed during the build; retry: " + path);
  }
}
std::optional<input_map> reported_inputs(const json &report) {
  const auto complete = report.object.find("dependenciesComplete");
  if (complete == report.object.end() || complete->second.type != json::kind::boolean || !complete->second.boolean) return std::nullopt;
  const auto &dependencies = report.at("dependencies");
  if (dependencies.type != json::kind::array || dependencies.array.empty()) return std::nullopt;
  input_map inputs;
  for (const auto &dependency : dependencies.array) {
    const auto path = string_value(dependency.at("path"), "dependency path");
    const auto digest = string_value(dependency.at("digest"), "dependency digest");
    if (!fs::path(path).is_absolute() || digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)
      throw std::runtime_error("compiler returned an invalid dependency identity");
    if (!inputs.emplace(path, digest).second) throw std::runtime_error("compiler returned duplicate dependency paths");
  }
  verify_inputs(inputs);
  return inputs;
}
bool compiler_files_complete(const json &report) {
  const auto complete = report.object.find("compilerFilesComplete");
  const auto files = report.object.find("compilerFiles");
  return complete != report.object.end() && complete->second.type == json::kind::boolean &&
         complete->second.boolean && files != report.object.end() && files->second.type == json::kind::array;
}
// The compiler tells us which runtime and linker it would select. Query that
// driver for startup objects, libraries and its linker rather than guessing a
// host installation layout. Missing identities disable reuse, not compilation.
bool native_inputs(input_map &inputs, const json &report, const project &value,
                    nilbuild::digest_phase *phase = nullptr, std::string *reason = nullptr) {
  const auto runtime = report.object.find("nativeRuntime"), linker = report.object.find("nativeLinker");
  if (runtime == report.object.end() || runtime->second.type != json::kind::string) return false;
  add_input(inputs, runtime->second.text, phase);
  if (linker == report.object.end() || linker->second.type != json::kind::string) return false;
  std::vector<fs::path> library_paths;
  const auto reported_paths = report.object.find("nativeLibraryPaths");
  if (reported_paths != report.object.end()) {
    for (const auto &path : string_list(reported_paths->second, "nativeLibraryPaths")) {
      if (!fs::path(path).is_absolute())
        throw std::runtime_error("compiler returned a relative native library path");
      library_paths.emplace_back(path);
    }
  }
  const auto files = nilbuild::native_toolchain_files(linker->second.text, value.directory,
                                                      runtime->second.text, library_paths, reason);
  if (!files) return false;
  for (const auto &file : *files) add_input(inputs, file, phase);
  return true;
}
struct build_task {
  std::size_t project_index;
  artifact_kind kind;
  fs::path output;
  std::optional<input_map> inputs;
  std::string key;
  std::unique_ptr<staging_directory> staging;
  bool cacheable = false;
  input_map native_files;
  ny::detail::RootedDirectory staging_identity;
  fs::path staged_output() const {
    if (kind == artifact_kind::loose_nil) return staging->path / "module.nil";
    if (kind == artifact_kind::object) return staging->path / ("module" + output.extension().string());
#ifdef _WIN32
    return staging->path / "program.exe";
#else
    return staging->path / "program";
#endif
  }
};
std::string build_key(const project &value, const build_task &task, const std::vector<std::string> &references,
                      const json &report) {
  auto description = describe(value);
  description.object["schema"] = json::str("nil.build.inputs.v1");
  const bool object = task.kind == artifact_kind::object;
  const bool native = task.kind == artifact_kind::native;
  description.object["target"] = json::str(object ? "object" : native ? "native" : "vm");
  description.object["packaging"] = json::str(object ? "object" : native ? "native" :
      task.kind == artifact_kind::bundle ? "bundle-binary" : "nil-text");
  if (value.cfg_target) description.object["cfgTarget"] = json::str(target_name(*value.cfg_target));
  if (object) description.object["generalRegsOnly"] = json::flag(value.general_regs_only);
  // Cache the effective policy, independent of option order and repetition.
  const auto &policy = value.features.effective;
  auto features = json::map();
  features.object["associatedTypes"] = json::flag(policy.associated_types);
  features.object["traitDefaults"] = json::flag(policy.trait_defaults);
  features.object["branchOwnership"] = json::flag(policy.branch_ownership);
  features.object["patternLoops"] = json::flag(policy.pattern_loops);
  features.object["effects"] = json::flag(policy.effects);
  features.object["refinements"] = json::flag(policy.refinements);
  features.object["proofs"] = json::flag(policy.proofs);
  features.object["source"] = json::list();
  for (const auto &name : policy.cfg_features)
    features.object["source"].array.push_back(json::str(name));
  description.object["features"] = std::move(features);
  description.object["hostPlatform"] = json::str(std::string(ny::compiler_target.platform));
  description.object["hostArchitecture"] = json::str(std::string(ny::compiler_target.arch));
  description.object["inputs"] = json::map();
  for (const auto &[path, digest] : *task.inputs) description.object["inputs"].object[path] = json::str(digest);
  auto environment = json::map();
  for (const auto *name : {"PATH", "NIL_STDLIB_PATH", "NY_STDLIB_PATH", "NIL_LIBRARY_PATH", "NY_LIBRARY_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH", "LD_PRELOAD", "LD_RUN_PATH", "LDEMULATION", "GNUTARGET", "COMPILER_PATH", "GCC_EXEC_PREFIX", "SDKROOT", "MACOSX_DEPLOYMENT_TARGET", "CPATH", "CPLUS_INCLUDE_PATH", "LANG", "LC_ALL", "LIB", "LIBPATH", "LINK", "_LINK_", "CL", "_CL_"}) {
    const char *value = std::getenv(name);
    environment.object[name] = value ? json::str(value) : json{};
  }
  description.object["environment"] = std::move(environment);
#if defined(__APPLE__)
  for (const auto *name : {"DEVELOPER_DIR", "TOOLCHAINS"}) {
    const char *value = std::getenv(name);
    description.object["environment"].object[name] = value ? json::str(value) : json{};
  }
#endif
  if (native && report.object.count("nativeLibraryPaths"))
    description.object["nativeLibraryPaths"] = report.at("nativeLibraryPaths");
  description.object["references"] = json::list();
  for (const auto &reference : references) description.object["references"].array.push_back(json::str(reference));
  return nil::detail::content_digest(nilbuild::dump(description));
}
bool reusable(const build_task &task) {
  if (!task.cacheable || !fs::is_regular_file(fs::symlink_status(task.output)) ||
      ((task.kind == artifact_kind::native || task.kind == artifact_kind::bundle) && !executable(task.output))) return false;
  try {
    const auto state = state_path(task.output);
    if (!fs::is_regular_file(fs::symlink_status(state))) return false;
    const auto data = nilbuild::parse_project_document(read_file(state, manifest_limit), state);
    return data.at("schema").text == "nil.build.state.v1" && data.at("key").text == task.key &&
        data.at("artifact").text == nil::detail::file_digest(task.output);
  } catch (const std::exception &) { return false; }
}
void publish_state(const build_task &task) {
  const auto state = state_path(task.output);
  if (!task.cacheable) {
    std::error_code ignored; fs::remove(state, ignored); return;
  }
  auto data = json::map();
  data.object["schema"] = json::str("nil.build.state.v1");
  data.object["key"] = json::str(task.key);
  data.object["artifact"] = json::str(nil::detail::file_digest(task.output));
  const auto temporary = task.staging->path / "state.nildata";
  write_new(temporary, nilbuild::serialize_project_document(data, "nildata"));
  fs::rename(temporary, state);
}
int failed_batch(const std::vector<nilbuild::process_result> &results) {
  for (const auto &result : results) if (result.started && result.status && !result.cancelled) return result.status;
  for (const auto &result : results) if (result.status) return result.status;
  return 0;
}

ny::detail::RootedDirectory inspect_debug_directory(const std::string &path) {
#ifdef __linux__
  const auto directory = ny::detail::inspect_rooted_directory_utf8(path);
  const auto private_directory = ny::detail::private_directory_utf8(path);
  if (!fs::path(path).is_absolute() || !directory.ok || directory.path != path ||
      !private_directory.ok || !private_directory.value)
    throw std::runtime_error("--debug-directory must be an existing physical owner-only directory: " + path);
  return directory;
#else
  (void)path;
  throw std::runtime_error("guarded debug builds are currently available on Linux");
#endif
}

void verify_debug_directory(const ny::detail::RootedDirectory &directory) {
  if (inspect_debug_directory(directory.path).identity != directory.identity)
    throw std::runtime_error("debug directory changed during the build; retry");
}

void publish_debug_artifact(const ny::detail::RootedDirectory &directory, const fs::path &temporary) {
  verify_debug_directory(directory);
#ifdef __linux__
  const auto source = temporary.lexically_relative(directory.path);
  const auto published = ny::detail::rename_verified_rooted_entry_utf8(
      directory.path, directory.identity, source.generic_string(), "program.nil", false);
  if (!published.ok) throw std::runtime_error("cannot publish debug artifact: " + published.error);
#else
  (void)temporary;
#endif
}

fs::path unused_debug_artifact(const ny::detail::RootedDirectory &directory) {
  const auto output = fs::path(directory.path) / "program.nil";
  if (fs::exists(fs::symlink_status(output)))
    throw std::runtime_error("debug artifact destination must not exist: " + output.string());
  return output;
}

void describe_debug_artifact(const fs::path &program, const fs::path &cwd, bool strict_bounds) {
  auto result = json::map();
  result.object["schema"] = json::str("nil.project.debug.v1");
  result.object["program"] = json::str(program.string());
  result.object["cwd"] = json::str(cwd.string());
  result.object["strictBounds"] = json::flag(strict_bounds);
  std::cout << nilbuild::dump(result) << '\n';
}

#ifdef __linux__
namespace rooted = ny::detail::workspace;
constexpr std::uint64_t standalone_source_limit = 16ULL * 1024 * 1024;
constexpr std::uint64_t standalone_artifact_limit = 256ULL * 1024 * 1024;

fs::path standalone_path(const std::string &requested, const workspace_guard &workspace) {
  const fs::path supplied(requested);
  if (std::find(supplied.begin(), supplied.end(), fs::path("..")) != supplied.end())
    throw std::runtime_error("workspace path uses a parent component: " + requested);
  return absolute(supplied, workspace.root());
}

std::string descriptor_path(int fd) { return "/proc/self/fd/" + std::to_string(fd); }

std::vector<char> snapshot_standalone_file(const workspace_guard &workspace,
    const std::string &identity, const fs::path &path, std::uint64_t limit) {
  auto selected = ny::detail::read_verified_rooted_snapshot_utf8(workspace.root().string(),
      identity, path.lexically_relative(workspace.root()).generic_string(), limit);
  if (!selected.ok) throw std::runtime_error("cannot read " + path.string() + ": " + selected.error);
  return std::move(selected.bytes);
}

int run_standalone_module(const fs::path &interpreter, const fs::path &logical_path,
                          const std::vector<char> &bytes,
                          const std::string &directory, const options &opts) {
  if (bytes.empty()) throw std::runtime_error("cannot run an empty NIL artifact");
  const rooted::WorkspaceFd sealed(nil::detail::create_sealed_file("nil-run-program",
      std::string_view(bytes.data(), bytes.size())));
  if (!sealed) throw std::runtime_error("cannot prepare an immutable NIL artifact");
  // Leave only the read-only, sealed contents available across exec; the
  // interpreter would otherwise reopen a path that could have changed.
  const rooted::WorkspaceFd input(::fcntl(sealed.get(), F_DUPFD, STDERR_FILENO + 1));
  if (!input) throw std::runtime_error("cannot retain the NIL artifact for the interpreter");
  std::vector<std::string> command{interpreter.string()};
  if (opts.no_ai) command.push_back("--no-ai");
  command.insert(command.end(), {"--program-path", logical_path.string(), descriptor_path(input.get())});
  if (!opts.program_arguments.empty()) command.push_back("--");
  command.insert(command.end(), opts.program_arguments.begin(), opts.program_arguments.end());
  check_cancelled();
  return nilbuild::run_program(command, directory);
}

std::string standalone_artifact_name(const fs::path &source, const fs::path &root) {
  auto stem = source.stem().string();
  // Leave room for the hash and extension on filesystems with 255-byte names.
  if (stem.size() > 240) {
    std::size_t width = 240;
    while ((static_cast<unsigned char>(stem[width]) & 0xc0) == 0x80) --width;
    stem.resize(width);
  }
  const auto digest = nil::detail::content_digest(source.lexically_relative(root).generic_string());
  return stem + "-" + digest.substr(0, 10) + ".nil";
}

int standalone_file(const options &opts, const fs::path &self, const fs::path &caller,
                    const workspace_guard &workspace) {
  nilbuild::cancellation_scope cancellation;
  const auto &identity = *opts.workspace_root_identity;
  const auto source = standalone_path(*opts.source, workspace);
  workspace.file(source, "standalone file");
  const char *root_error = nullptr;
  const auto opened = rooted::open_verified_root(workspace.root().string(), identity, root_error);
  if (!opened) throw std::runtime_error(root_error ? root_error : "cannot open verified workspace");
  const auto directory = descriptor_path(opened.get());

  if (lower(source.extension().string()) == ".nil") {
    const bool debugging = opts.command == "debug-build";
    if ((!debugging && opts.command != "run") || opts.artifact_directory)
      throw std::runtime_error("a .nil artifact requires run or debug-build without --artifact-directory");
    const auto bytes = snapshot_standalone_file(workspace, identity, source, standalone_artifact_limit);
    workspace.verify_root();
    if (debugging) {
      if (bytes.empty()) throw std::runtime_error("cannot debug an empty NIL artifact");
      const auto session = inspect_debug_directory(*opts.debug_directory);
      const auto output = unused_debug_artifact(session);
      check_cancelled();
      const auto published = ny::detail::publish_verified_rooted_file_utf8(
          session.path, session.identity, "program.nil", bytes, false);
      if (!published.ok) throw std::runtime_error("cannot snapshot debug artifact: " + published.error);
      describe_debug_artifact(output, workspace.root(), false);
      return 0;
    }
    return run_standalone_module(tool_path("nilinterpreter", opts.interpreter, self, caller), source, bytes, directory, opts);
  }
  if (!source_extension(source)) throw std::runtime_error("choose a .ny, .matrix, .mat or .hvb source file");
  const auto contents = snapshot_standalone_file(workspace, identity, source, standalone_source_limit);
  const auto verify_source = [&] {
    workspace.verify_root();
    if (snapshot_standalone_file(workspace, identity, source, standalone_source_limit) != contents)
      throw std::runtime_error("standalone source changed during the operation; retry");
  };
  const auto compiler = tool_path("nilcompiler", opts.compiler, self, caller);
  project value;
  value.features = opts.features;
  value.entry = source;
  if (opts.sdk) value.sdk = absolute(*opts.sdk, caller);
  if (source.parent_path() != workspace.root()) value.include_paths.push_back(source.parent_path());
  value.include_paths.push_back(workspace.root());
  nilbuild::process_options compiler_options;
  compiler_options.close_stdin = true;
  const auto execute_compiler = [&](const std::vector<std::string> &command) {
    return nilbuild::execute_many({{command, directory}}, 1, compiler_options).front();
  };
  if (opts.command == "check") {
    const auto checked = execute_compiler(analysis_arguments(value, compiler));
    check_cancelled();
    verify_source();
    json report;
    return analysis_result(value, checked, opts.format, report);
  }

  std::optional<fs::path> interpreter;
  if (opts.command == "run") interpreter = tool_path("nilinterpreter", opts.interpreter, self, caller);
  std::optional<ny::detail::RootedDirectory> debug_directory;
  if (opts.debug_directory) debug_directory = inspect_debug_directory(*opts.debug_directory);
  const auto destination = debug_directory ? fs::path(debug_directory->path)
                                           : standalone_path(opts.artifact_directory.value_or("build"), workspace);
  const auto output = debug_directory ? unused_debug_artifact(*debug_directory)
                                      : destination / standalone_artifact_name(source, workspace.root());
  if (!debug_directory) {
    workspace.directory(destination, "artifact directory", true);
    workspace.file(output, "VM artifact", true);
  }
  std::vector<char> artifact;
  {
    if (debug_directory) verify_debug_directory(*debug_directory);
    staging_directory stage(debug_directory ? destination : fs::absolute(fs::temp_directory_path()));
    const auto staged = stage.path / "program.nil";
    std::vector<std::string> arguments{compiler.string(), "--quiet", "--no-bundle", "--emit-binary-nil", "--debug-info"};
    add_project_arguments(arguments, value);
    arguments.insert(arguments.end(), {"--output", staged.string(), source.string()});
    const auto compiled = execute_compiler(arguments);
    std::cerr << compiled.output << compiled.error;
    if (compiled.status) {
      check_cancelled();
      if (opts.command == "build" && !compiled.signal && !compiled.cancelled) {
        try {
          auto diagnostic_options = compiler_options;
          diagnostic_options.time_limit = std::chrono::seconds(10);
          const auto analyzed = nilbuild::execute_many({{analysis_arguments(value, compiler), directory}},
                                                      1, diagnostic_options).front();
          check_cancelled();
          if (analyzed.status == 1 && !analyzed.output.empty()) {
            verify_source();
            const auto report = validated_analysis_report(analyzed.output);
            if (!report.at("success").boolean) std::cout << analyzed.output;
          }
        } catch (const std::exception &) {
          check_cancelled();
        }
      }
      return compiled.status;
    }
    auto produced = ny::detail::read_rooted_file_snapshot_utf8(stage.path.string(), "program.nil", standalone_artifact_limit);
    if (!produced.ok || produced.bytes.size() < 4 || std::memcmp(produced.bytes.data(), "NIL\0", 4) != 0)
      throw std::runtime_error("compiler succeeded without creating a binary NIL artifact");
    verify_source();
    check_cancelled();
    if (debug_directory) {
      if (fs::hard_link_count(staged) != 1)
        throw std::runtime_error("debug artifact must have a single link");
      publish_debug_artifact(*debug_directory, staged);
      describe_debug_artifact(output, workspace.root(), false);
      return 0;
    }
    artifact = std::move(produced.bytes);
  }

  const auto relative = destination.lexically_relative(workspace.root()).generic_string();
  if (relative != ".") {
    const auto created = ny::detail::create_verified_rooted_entry_utf8(
        workspace.root().string(), identity, relative, "directory", true);
    if (!created.ok) workspace.directory(destination, "artifact directory");
  }
  check_cancelled();
  const auto published = ny::detail::publish_verified_rooted_file_utf8(workspace.root().string(),
      identity, output.lexically_relative(workspace.root()).generic_string(), artifact);
  if (!published.ok) throw std::runtime_error("cannot publish VM artifact: " + published.error);
  workspace.verify_root();
  check_cancelled();
  if (interpreter) return run_standalone_module(*interpreter, output, artifact, directory, opts);
  std::cout << output.string() << '\n';
  return 0;
}
#endif

int build(const project &root, const options &opts, const fs::path &compiler, const fs::path &self,
          const fs::path &caller, const std::optional<fs::path> &interpreter, const workspace_guard &workspace,
          const ny::detail::RootedDirectory *debug_directory = nullptr,
          nilbuild::guarded_native_artifact *native_program = nullptr) {
  nilbuild::cancellation_scope cancellation;
  const auto graph = load_graph(root, opts, caller, workspace);
  const bool guarded_native = workspace && opts.target == "native";
  const fs::path debug_output = debug_directory ? unused_debug_artifact(*debug_directory) : fs::path{};
  if (debug_directory) {
    protect_metadata_input(debug_output, graph.projects);
    for (const auto &value : graph.projects)
      for (const auto &path : {value.file, value.entry, value.vm_output(), value.native_output()})
        if (same_path(debug_output, path))
          throw std::runtime_error("debug artifact would overlap a project input or output: " + path.string());
  }
  output_locks locks;
  std::vector<std::vector<artifact>> plan;
  for (std::size_t i = 0; i < graph.projects.size(); ++i) {
    const auto &value = graph.projects[i];
    plan.push_back(value.selected_outputs(opts));
    protect_workspace_output(value, workspace, guarded_native);
    // Only the primary debug artifact is redirected. References may publish
    // normal VM outputs for importers, with the usual locks and cache policy.
    if (debug_directory && i == 0) continue;
    // Each guarded Native build publishes fresh bytes. It neither trusts
    // another invocation's output nor updates its unguarded cache state.
    if (guarded_native) continue;
    for (const auto &item : plan.back()) locks.acquire(item.output);
  }
  std::set<std::size_t> complete;
  const auto protect_build_input = [&](const std::string &input) {
    protect_metadata_input(input, graph.projects);
    for (std::size_t other = 0; other < plan.size(); ++other) {
      if (complete.count(other)) continue;
      for (const auto &item : plan[other])
        if (same_path(input, item.output))
          throw std::runtime_error("output would overwrite a consumed build input; declare projectReferences to order generated imports: " + input);
    }
  };
  while (complete.size() < graph.projects.size()) {
    check_cancelled();
    workspace.verify_root();
    std::vector<std::size_t> ready;
    std::vector<nilbuild::process_command> analysis_commands;
    for (std::size_t i = 0; i < graph.projects.size(); ++i) {
      if (complete.count(i) || !std::all_of(graph.dependencies[i].begin(), graph.dependencies[i].end(), [&](auto dependency) { return complete.count(dependency); })) continue;
      recheck_workspace_inputs(graph.projects[i], opts, workspace);
      ready.push_back(i);
      analysis_commands.push_back({analysis_arguments(graph.projects[i], compiler), graph.projects[i].directory});
    }
    if (ready.empty()) throw std::runtime_error("project graph has no ready work");
    const auto analyses = nilbuild::execute_many(analysis_commands, opts.jobs);
    std::vector<json> reports(ready.size());
    int status = failed_batch(analyses);
    for (std::size_t i = 0; i < ready.size(); ++i) if (analyses[i].started) {
      const auto analyzed = analysis_result(graph.projects[ready[i]], analyses[i], std::nullopt, reports[i]);
      if (!status) status = analyzed;
    }
    if (status) return status;
    // Darwin's shared cache is several GiB. Hash its complete contents once
    // for this preparation phase, shared across ready projects and targets.
    // Other hosts retain their existing read behavior. Sources/manifests never
    // use this memo, and verification below always starts with an empty one.
    nilbuild::digest_phase prepared_shared;
    nilbuild::digest_phase *preparation = nullptr;
#if defined(__APPLE__)
    // Exclude every source/manifest before any shared input is memoized. A
    // compiler report can legitimately overlap inventories; even a symlinked
    // source advertised as a module must keep independent fresh checks.
    for (const auto &value : graph.projects) {
      prepared_shared.exclude(value.file); prepared_shared.exclude(value.entry);
    }
    for (const auto &report : reports) {
      const auto dependencies = report.object.find("dependencies");
      if (dependencies == report.object.end() || dependencies->second.type != json::kind::array) continue;
      for (const auto &dependency : dependencies->second.array)
        prepared_shared.exclude(string_value(dependency.at("path"), "dependency path"));
    }
    preparation = &prepared_shared;
#endif
    std::vector<build_task> tasks;
    std::vector<nilbuild::process_command> commands;
    for (std::size_t i = 0; i < ready.size(); ++i) {
      const auto index = ready[i];
      const auto &value = graph.projects[index];
      recheck_workspace_inputs(value, opts, workspace);
      const auto sources = reported_inputs(reports[i]);
      if (sources) for (const auto &[input, digest] : *sources) {
        (void)digest;
        protect_build_input(input);
      }
      if (nil::detail::file_digest(value.file) != value.manifest_digest) throw std::runtime_error("project manifest changed during the build; retry");
      std::vector<std::string> references;
      for (const auto dependency : graph.dependencies[index])
        for (const auto &item : plan[dependency])
          references.push_back(nil::detail::file_digest(item.output));
      for (const auto &item : plan[index]) {
        const bool native = item.kind == artifact_kind::native;
        const bool bundled = item.kind == artifact_kind::bundle;
        const bool object = item.kind == artifact_kind::object;
        const bool debug = debug_directory && index == 0;
        build_task task{index, item.kind, debug ? debug_output : item.output,
                        sources.value_or(input_map{}), {}, {},
                        !debug && sources.has_value() && compiler_files_complete(reports[i]), {}, {}};
        if (task.inputs) {
          add_input(*task.inputs, value.file); add_input(*task.inputs, value.entry);
          add_input(*task.inputs, compiler, preparation); add_input(*task.inputs, self, preparation);
          // The interpreter is part of a bundled program's bytes. Record the
          // exact selected stub and pass that same path to the compiler.
          if (bundled) add_input(*task.inputs, interpreter.value(), preparation);
          if (reports[i].object.count("compilerFiles")) {
            for (const auto &file : string_list(reports[i].at("compilerFiles"), "compilerFiles")) add_input(*task.inputs, file, preparation);
          }
          if (native) {
            std::string reason;
            if (!native_inputs(task.native_files, reports[i], value, preparation, &reason)) {
              task.cacheable = false;
              if (!reason.empty()) std::cerr << "nilbuild: native reuse unavailable: " << reason << '\n';
            }
            task.inputs->insert(task.native_files.begin(), task.native_files.end());
          }
        }
        if (task.inputs) {
          for (const auto &[input, digest] : *task.inputs) {
            (void)digest;
            protect_build_input(input);
          }
          if (task.cacheable) task.key = build_key(value, task, references, reports[i]);
        }
        protect_workspace_output(value, workspace, guarded_native);
        protect_inputs(value);
        if (!guarded_native && !opts.rebuild && reusable(task)) {
          std::cerr << "nilbuild: up to date: " << task.output.string() << '\n';
          continue;
        }
        std::cerr << "nilbuild: building " << value.name << " ("
                  << (object ? "object" : native ? "native" : bundled ? "vm bundle" : "vm NIL") << ")\n";
        if (debug) verify_debug_directory(*debug_directory);
        task.staging = std::make_unique<staging_directory>(
            guarded_native ? fs::absolute(fs::temp_directory_path()) : task.output.parent_path());
#ifdef __linux__
        if (guarded_native) task.staging_identity = inspect_debug_directory(task.staging->path.string());
#endif
        std::vector<std::string> arguments{compiler.string(), object ? "--emit-object" :
            native ? "--native" : bundled ? "--bundle" : "--no-bundle"};
        if (object && value.general_regs_only) arguments.push_back("--general-regs-only");
        if (bundled) {
          arguments.insert(arguments.end(), {"--emit-binary-nil", "--interpreter", interpreter->string()});
          if (value.strict_bounds()) arguments.push_back("--bundle-strict-bounds");
        }
        if (debug) arguments.push_back("--debug-info");
        add_project_arguments(arguments, value);
        arguments.insert(arguments.end(), {"--output", task.staged_output().string(), value.entry.string()});
        commands.push_back({std::move(arguments), value.directory});
        tasks.push_back(std::move(task));
      }
    }
    if (!commands.empty()) {
      const auto compiled = nilbuild::execute_many(commands, opts.jobs);
      for (const auto &result : compiled) std::cerr << result.output << result.error;
      if (const auto failed = failed_batch(compiled)) return failed;
      nilbuild::digest_phase verified_shared;
      nilbuild::digest_phase *verification = nullptr;
#if defined(__APPLE__)
      verified_shared.inherit_exclusions(prepared_shared);
      verification = &verified_shared;
#endif
      // Re-resolve the graph after a compilation before publishing cacheable
      // artifacts. This catches new shadowing files as well as modified inputs.
      for (std::size_t i = 0; i < ready.size(); ++i) {
        const auto index = ready[i];
        if (std::none_of(tasks.begin(), tasks.end(), [&](const auto &task) { return task.project_index == index; }) || !reported_inputs(reports[i])) continue;
        json current;
        const auto &value = graph.projects[index];
        recheck_workspace_inputs(value, opts, workspace);
        const auto checked = analysis_result(value, nilbuild::execute(analysis_arguments(value, compiler), value.directory), std::nullopt, current);
        if (checked) return checked;
        if (nilbuild::dump(current.at("dependencies")) != nilbuild::dump(reports[i].at("dependencies")) || !reported_inputs(current))
          throw std::runtime_error("dependency graph changed during the build; retry: " + value.file.string());
        if (compiler_files_complete(current) != compiler_files_complete(reports[i]))
          throw std::runtime_error("compiler module identity completeness changed during the build; retry: " + value.file.string());
        if (current.object.count("compilerFiles") != reports[i].object.count("compilerFiles") ||
            (current.object.count("compilerFiles") &&
             nilbuild::dump(current.at("compilerFiles")) !=
                 nilbuild::dump(reports[i].at("compilerFiles"))))
          throw std::runtime_error("compiler module graph changed during the build; retry: " + value.file.string() +
                                   compiler_module_difference(reports[i], current));
        for (const auto &task : tasks) if (task.project_index == index && task.kind == artifact_kind::native && task.cacheable) {
          input_map current_native;
          if (!native_inputs(current_native, current, value, verification) || current_native != task.native_files ||
              (current.object.count("nativeLibraryPaths") &&
               (!reports[i].object.count("nativeLibraryPaths") ||
                nilbuild::dump(current.at("nativeLibraryPaths")) !=
                    nilbuild::dump(reports[i].at("nativeLibraryPaths")))))
            throw std::runtime_error("native toolchain changed during the build; retry: " + value.file.string());
        }
      }
      for (const auto &task : tasks) {
        const auto temporary = task.staged_output();
        const bool debug = debug_directory && task.project_index == 0;
        if (debug) verify_debug_directory(*debug_directory);
        else if (!guarded_native) workspace.file(temporary, "staged artifact");
        if (!fs::is_regular_file(fs::symlink_status(temporary))) throw std::runtime_error("compiler succeeded without creating a regular output artifact");
        if (debug && fs::hard_link_count(temporary) != 1) throw std::runtime_error("debug artifact must have a single link");
        if ((task.kind == artifact_kind::native || task.kind == artifact_kind::bundle) && !executable(temporary))
          throw std::runtime_error("compiler executable artifact is not executable");
        if (task.inputs) verify_inputs(*task.inputs, verification, preparation);
        protect_workspace_output(graph.projects[task.project_index], workspace, guarded_native);
        protect_inputs(graph.projects[task.project_index]);
      }
      check_cancelled();
      for (const auto &task : tasks) {
        protect_workspace_output(graph.projects[task.project_index], workspace, guarded_native);
#ifdef __linux__
        if (guarded_native) {
          try {
            auto published = nilbuild::publish_guarded_native(workspace, task.output, task.staging_identity,
                task.staged_output().filename(),
                [] { return !nilbuild::pending_signal; });
            if (native_program && task.project_index == 0) *native_program = std::move(published);
          } catch (...) {
            check_cancelled();
            throw;
          }
          continue;
        }
#endif
        if (debug_directory && task.project_index == 0) {
          publish_debug_artifact(*debug_directory, task.staged_output());
          continue;
        }
        fs::rename(task.staged_output(), task.output);
        publish_state(task);
      }
    }
    check_cancelled();
    complete.insert(ready.begin(), ready.end());
  }
  workspace.verify_root();
  return 0;
}
} // namespace

int main(int argc, char **argv) {
  ny::use_untranslated_standard_streams();
  try {
    if (argc == 2 && std::string(argv[1]) == "--version") {
      std::cout << "nilbuild " << NIL_VERSION << '\n'; return 0;
    }
    if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
      usage(); return 0;
    }
    const auto opts = parse_options(argc, argv);
    const auto caller = fs::current_path();
    const workspace_guard workspace(opts.workspace_root, opts.workspace_root_identity);
#ifdef __linux__
    if (opts.source) return standalone_file(opts, self_path(argv[0], caller), caller, workspace);
#endif
    if (opts.command == "init") return workspace ? create_guarded_project(opts, workspace) : create_project(opts, caller);
    const auto value = load_project(discover_project(opts, caller, workspace), opts, caller, workspace);
    if (opts.command == "convert") return convert_project(value, opts, caller);
    if (opts.command == "fetch") {
      for (const auto &package : value.packages)
        std::cout << package.name << ' ' << package.commit << ' ' << package.directory.string() << '\n';
      return 0;
    }
    if (workspace && (opts.command == "describe" || opts.command == "check"))
      load_graph(value, opts, caller, workspace);
    if (opts.command == "describe") {
      auto description = describe(value);
#ifdef __linux__
      if (workspace) description.object["guardedNative"] = json::flag(true);
#endif
      std::cout << nilbuild::serialize_project_document(description, opts.format.value_or("nildata"));
      return 0;
    }
    const auto self = self_path(argv[0], caller);
    const auto compiler = tool_path("nilcompiler", opts.compiler, self, caller);
    if (opts.command == "debug-build") {
      const auto directory = inspect_debug_directory(*opts.debug_directory);
      const auto status = build(value, opts, compiler, self, caller, std::nullopt, workspace, &directory);
      if (status != 0) return status;
      describe_debug_artifact(fs::path(directory.path) / "program.nil", value.directory, value.strict_bounds());
      return 0;
    }
    if (opts.command == "test") {
      const auto tester = tool_path("niltest", opts.tester, self, caller);
      std::vector<std::string> command{tester.string(), "run", "--compiler", compiler.string(),
          "--jobs", std::to_string(opts.jobs)};
      if (opts.services) command.push_back("--services");
      // Only niltest decodes replay tokens. Let it choose the route and
      // discover an interpreter if that route needs one.
      if (opts.replay) command.insert(command.end(), {"--replay", *opts.replay});
      else {
        command.insert(command.end(), {"--target", opts.target});
        command.insert(command.end(), opts.generated_test_options.begin(), opts.generated_test_options.end());
      }
      if (opts.replay ? opts.interpreter.has_value() : opts.target != "native") {
        command.push_back("--interpreter");
        command.push_back(tool_path("nilinterpreter", opts.interpreter, self, caller).string());
      }
      add_project_arguments(command, value);
      if (opts.format) command.insert(command.end(), {"--format", *opts.format});
      if (opts.filter) command.insert(command.end(), {"--filter", *opts.filter});
      if (opts.timeout) command.insert(command.end(), {"--timeout", *opts.timeout});
      for (const auto &id : opts.test_ids) command.insert(command.end(), {"--test-id", id});
      command.push_back(value.entry.string());
      return nilbuild::run_program(command, value.directory);
    }
    if (opts.command == "check") {
      if (opts.cfg_target && !value.references.empty()) {
        const auto graph = load_graph(value, opts, caller, workspace);
        for (const auto index : graph.check_order) {
          if (index == 0) continue;
          if (const int status = check(graph.projects[index], compiler, opts, workspace, true))
            return status;
        }
      }
      return check(value, compiler, opts, workspace);
    }
    const bool native = opts.target == "native";
    // Bundles need their exact interpreter at build time. Loose NIL needs it
    // only when run. A completed bundle executes without an external runner.
    std::optional<fs::path> interpreter;
    if (!native && opts.target != "object" && (!opts.no_bundle || opts.command == "run"))
      interpreter = tool_path("nilinterpreter", opts.interpreter, self, caller);
    nilbuild::guarded_native_artifact native_program;
    const int status = build(value, opts, compiler, self, caller, interpreter, workspace, nullptr, &native_program);
    if (status != 0) return status;
    if (opts.command == "build") {
      for (const auto &item : value.selected_outputs(opts)) std::cout << item.output.string() << '\n';
      return 0;
    }
    const auto output = native ? value.native_output() : value.vm_output(opts.no_bundle);
    workspace.directory(value.directory, "project directory");
    workspace.file(output, native ? "native artifact" : "VM artifact");
    std::vector<std::string> command;
    if (native || !opts.no_bundle) command.push_back(output.string());
    else {
      command = {interpreter->string(), output.string()};
      // The project's edition decides its semantics, so it travels with the
      // invocation rather than being left to the caller's environment.
      if (value.strict_bounds()) command.insert(command.begin() + 1, "--strict-bounds");
    }
    if (opts.no_ai) command.insert(command.begin() + 1, "--no-ai");
    // Both the standalone and bundled interpreter have their own options.
    // Forward program flags without allowing them to change runtime policy.
    if (!native && !opts.program_arguments.empty()) command.push_back("--");
    command.insert(command.end(), opts.program_arguments.begin(), opts.program_arguments.end());
#ifdef __linux__
    if (workspace && native) nilbuild::run_guarded_native(workspace, value.directory, command, native_program);
#endif
    return nilbuild::run_program(command, value.directory);
  } catch (const build_cancelled &cancelled) {
    return cancelled.status;
  } catch (const std::exception &error) {
    std::cerr << "nilbuild: " << error.what() << '\n';
    return 2;
  }
}
