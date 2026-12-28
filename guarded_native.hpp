#pragma once

#ifdef __linux__
#include "workspace.hpp"
#include "../nilcompiler/src/secure_workspace_mutation.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>

extern char **environ;

namespace nilbuild {
namespace rooted = ny::detail::workspace;

struct guarded_native_artifact {
  rooted::WorkspaceFd descriptor;
  struct stat identity {};
};

inline bool unchanged_native_artifact(const struct stat &first, const struct stat &now) {
  return rooted::same_inode(first, now) && first.st_size == now.st_size &&
      now.st_uid == ::geteuid() && S_ISREG(now.st_mode) && now.st_nlink == 1 &&
      (now.st_mode & 07777) == 0700 && first.st_mtim.tv_sec == now.st_mtim.tv_sec &&
      first.st_mtim.tv_nsec == now.st_mtim.tv_nsec && first.st_ctim.tv_sec == now.st_ctim.tv_sec &&
      first.st_ctim.tv_nsec == now.st_ctim.tv_nsec;
}

inline guarded_native_artifact publish_guarded_native(
    const workspace_guard &workspace, const std::filesystem::path &output,
    const ny::detail::RootedDirectory &staging, const std::filesystem::path &staged_name,
    const std::function<bool()> &ready_to_publish) {
  constexpr std::uint64_t maximum_artifact_bytes = 256ULL * 1024 * 1024;
  const char *reason = nullptr;
  auto staging_root = rooted::open_verified_root(staging.path, staging.identity, reason);
  struct stat stage {}, compiler_output {};
  if (!staging_root || ::fstat(staging_root.get(), &stage) != 0 || stage.st_uid != ::geteuid() ||
      (stage.st_mode & 07777) != 0700)
    throw std::runtime_error("cannot open the private native staging directory");
  auto compiled = rooted::open_regular_file(staging_root.get(), staged_name, O_RDONLY, compiler_output);
  if (!compiled || compiler_output.st_uid != ::geteuid() || compiler_output.st_nlink != 1 ||
      (compiler_output.st_mode & (S_ISUID | S_ISGID)) || ::fchmod(compiled.get(), 0700) != 0)
    throw std::runtime_error("cannot verify the compiler's native output");
  auto snapshot = ny::detail::read_verified_rooted_snapshot_utf8(staging.path, staging.identity,
      staged_name.string(), maximum_artifact_bytes, false, true);
  if (!snapshot.ok) throw std::runtime_error("cannot read the compiler's native output: " + snapshot.error);
  if (!rooted::names_inode(staging_root.get(), staged_name.c_str(), compiler_output) ||
      snapshot.bytes.size() < 16 || std::memcmp(snapshot.bytes.data(), "\x7f" "ELF", 4) != 0)
    throw std::runtime_error("compiler did not create a verified native ELF artifact");

  const auto root = workspace.root().string();
  const auto identity = workspace.identity();
  const auto components = rooted::path_components(output.lexically_relative(workspace.root()).generic_string());
  if (!components) throw std::runtime_error("invalid guarded native output path");
  const auto depth = components->size() - 1;
  if (depth) {
    const auto output_directory = output.parent_path().lexically_relative(workspace.root()).generic_string();
    workspace.directory(output.parent_path(), "native output directory", true);
    if (!std::filesystem::is_directory(output.parent_path())) {
      const auto created = ny::detail::create_verified_rooted_entry_utf8(root, identity, output_directory, "directory", true);
      if (!created.ok) workspace.directory(output.parent_path(), "native output directory");
    }
  }
  auto anchored = rooted::open_verified_root(root, identity, reason);
  if (!anchored) throw std::runtime_error("cannot open verified native output root");
  auto parent = rooted::walk_directory(anchored.get(), *components, depth);
  if (!parent) throw std::runtime_error("cannot open the native output directory");

  guarded_native_artifact artifact;
  const auto verified = [&](int written) {
    struct stat staged {}, named {};
    if (::fstat(written, &staged) != 0) return false;
    auto opened = rooted::open_regular_file(parent.get(), components->back(), O_RDONLY, named);
    if (!opened || !unchanged_native_artifact(staged, named) ||
        !rooted::directory_still_reached(anchored.get(), *components, depth, parent.get())) return false;
    artifact.identity = named;
    artifact.descriptor = std::move(opened);
    return true;
  };
  const auto published = rooted::publish_file_at(root, identity, *components, parent.get(), snapshot.bytes,
                                                 true, verified, true, ready_to_publish);
  if (!published.ok) throw std::runtime_error("cannot publish guarded native artifact: " + published.error);
  return artifact;
}

[[noreturn]] inline void run_guarded_native(const workspace_guard &workspace,
    const std::filesystem::path &directory, const std::vector<std::string> &arguments,
    const guarded_native_artifact &artifact) {
  workspace.verify_root();
  const auto relative = directory.lexically_relative(workspace.root()).generic_string();
  const auto components = relative == "." ? std::optional(rooted::PathComponents{}) : rooted::path_components(relative);
  if (!components) throw std::runtime_error("invalid guarded native project directory");
  const char *reason = nullptr;
  auto anchored = rooted::open_verified_root(workspace.root().string(), workspace.identity(), reason);
  if (!anchored) throw std::runtime_error("cannot open verified native project root");
  auto working = rooted::walk_directory(anchored.get(), *components, components->size());
  const std::filesystem::path executable(arguments.front());
  const auto destination = rooted::path_components(executable.lexically_relative(workspace.root()).generic_string());
  if (!destination) throw std::runtime_error("invalid guarded native executable path");
  auto parent = rooted::walk_directory(anchored.get(), *destination, destination->size() - 1);
  struct stat current {};
  if (!working || !parent || !artifact.descriptor ||
      !rooted::directory_still_reached(anchored.get(), *components, components->size(), working.get()) ||
      !rooted::directory_still_reached(anchored.get(), *destination, destination->size() - 1, parent.get()) ||
      !rooted::names_inode(parent.get(), destination->back().c_str(), artifact.identity) ||
      ::fstat(artifact.descriptor.get(), &current) != 0 || !unchanged_native_artifact(artifact.identity, current))
    throw std::runtime_error("native executable or project directory changed before launch");
  workspace.verify_root();
  if (::fchdir(working.get()) != 0) throw std::runtime_error("cannot enter verified native project directory");

  std::vector<char *> argv;
  for (const auto &argument : arguments) argv.push_back(const_cast<char *>(argument.c_str()));
  argv.push_back(nullptr);
  std::cout.flush(); std::cerr.flush();
  ::fexecve(artifact.descriptor.get(), argv.data(), environ);
  throw std::runtime_error("cannot execute verified native program: " + std::string(std::strerror(errno)));
}
} // namespace nilbuild
#else
namespace nilbuild {
struct guarded_native_artifact {};
}
#endif
