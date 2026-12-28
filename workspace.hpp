#pragma once

#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef __linux__
#include <sys/stat.h>
#endif

namespace nilbuild {

namespace fs = std::filesystem;

class workspace_guard {
public:
  workspace_guard() = default;

  workspace_guard(const std::optional<std::string> &requested,
                  const std::optional<std::string> &expected_identity) {
    if (!requested) {
      if (expected_identity) throw std::runtime_error("--workspace-root-identity requires --workspace-root");
      return;
    }
#ifdef __linux__
    const fs::path supplied(*requested);
    if (!supplied.is_absolute()) fail("root must be an absolute directory", supplied);
    root_ = supplied.lexically_normal();
    if (root_.filename().empty()) root_ = root_.parent_path();
    struct stat metadata{};
    if (!read_root(metadata)) fail("root must be an existing physical directory", supplied);
    root_device_ = metadata.st_dev;
    root_inode_ = metadata.st_ino;
    // Match the nil.std.io::inspect_rooted_directory device/inode encoding.
    if (expected_identity && *expected_identity != identity())
      fail("root identity changed", supplied);
#else
    throw std::runtime_error("workspace guard is currently available on Linux");
#endif
  }

  explicit operator bool() const { return !root_.empty(); }
  const fs::path &root() const { return root_; }

#ifdef __linux__
  std::string identity() const {
    return std::to_string(static_cast<std::uintmax_t>(root_device_)) + ":" +
           std::to_string(static_cast<std::uintmax_t>(root_inode_));
  }
#endif

  void verify_root() const {
#ifdef __linux__
    if (!*this) return;
    struct stat metadata{};
    if (!read_root(metadata) || metadata.st_dev != root_device_ || metadata.st_ino != root_inode_)
      fail("root changed during the operation", root_);
#endif
  }

  void directory(const fs::path &path, const std::string &role, bool may_be_missing = false) const {
    verify(path, role, true, may_be_missing, false);
  }

  void file(const fs::path &path, const std::string &role, bool may_be_missing = false) const {
    verify(path, role, false, may_be_missing, false);
  }

  // Only paths computed by nilbuild may enter the reserved state directory.
  void state(const fs::path &path, bool is_directory) const {
    verify(path, "build state", is_directory, true, true);
  }

private:
  fs::path root_;
#ifdef __linux__
  dev_t root_device_{};
  ino_t root_inode_{};

  bool read_root(struct stat &metadata) const {
    std::error_code error;
    const auto canonical = fs::canonical(root_, error);
    return !error && canonical == root_ && ::lstat(root_.c_str(), &metadata) == 0 && S_ISDIR(metadata.st_mode);
  }
#endif

  [[noreturn]] static void fail(const std::string &reason, const fs::path &path) {
    throw std::runtime_error("workspace guard: " + reason + ": " + path.string());
  }

  void verify(const fs::path &path, const std::string &role, bool is_directory,
              bool may_be_missing, bool allow_state) const {
    if (!*this) return;
    verify_root();
    const auto relative = path.lexically_relative(root_);
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
      fail(role + " is outside the workspace", path);
    if (relative == ".") {
      if (!is_directory) fail(role + " must be a regular file", path);
      return;
    }
    fs::path current = root_;
    for (const auto &component : relative) {
      if (component == ".." || (!allow_state && component == ".nilbuild"))
        fail(role + " uses a parent component or reserved .nilbuild directory", path);
    }
    for (auto component = relative.begin(); component != relative.end(); ++component) {
      current /= *component;
      std::error_code error;
      const auto status = fs::symlink_status(current, error);
      if (error == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found) {
        if (may_be_missing) return;
        fail(role + " does not exist", current);
      }
      if (error) fail("cannot inspect " + role, current);
      if (fs::is_symlink(status)) fail(role + " uses a symbolic link", current);
      if (is_directory || std::next(component) != relative.end()) {
        if (!fs::is_directory(status)) fail(role + " requires a directory", current);
      } else if (!fs::is_regular_file(status) || fs::hard_link_count(current, error) != 1 || error) {
        fail(role + " must be a singly linked regular file", current);
      }
    }
  }
};

}  // namespace nilbuild
