#pragma once

#include "project_format.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace nilbuild {

inline json starter_manifest(const std::string &name, const std::string &entry,
                             const std::string &include, const std::string &output) {
  auto data = json::map();
  data.object["schema"] = json::str("nil.project.v1");
  data.object["name"] = json::str(name);
  data.object["entry"] = json::str(entry);
  data.object["includePaths"] = json::list();
  data.object["includePaths"].array.push_back(json::str(include));
  data.object["outputDirectory"] = json::str(output);
  auto policy = json::map();
  policy.object["disabledRules"] = json::list();
  policy.object["warningsAsErrors"] = json::flag(false);
  data.object["analysis"] = std::move(policy);
  return data;
}

struct starter_project {
  std::string entry;
  std::vector<std::pair<std::string, std::string>> files;
};

inline starter_project project_starter(const std::string &name, const std::string &language) {
  const auto alphanumeric = [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  };
  if (name.empty() || name.size() > 80 || !alphanumeric(name.front()) || name.back() == ' ' ||
      std::any_of(name.begin(), name.end(), [&](unsigned char c) {
        return !alphanumeric(c) && c != ' ' && c != '-' && c != '_';
      }))
    throw std::runtime_error("use a project name with letters, numbers, spaces, hyphens, or underscores (up to 80 characters)");
  if (language != "matrix" && language != "ny" && language != "mixed")
    throw std::runtime_error("choose ny, matrix or mixed for --language");

  std::string artifact;
  bool previous_space = false;
  for (const char c : name) {
    if (c != ' ' || !previous_space) artifact += c == ' ' ? '-' : c;
    previous_space = c == ' ';
  }

  constexpr auto ny_main = R"(fn main() -> i32
    println("Hello from Ny")
    return 0
end fn
)";
  constexpr auto matrix_main = R"(book application

main returns override integer begin paragraph
    say "Hello from Matrix"
    give 0
end paragraph
)";
  constexpr auto mixed_main = R"(book application

read everything from greeting

main returns override integer begin paragraph
    say greeting with "Ny and Matrix"
    give 0
end paragraph
)";
  constexpr auto greeting = R"(module greeting

pub fn greeting(name: text) -> text
    return "Hello from " + name
end fn
)";
  constexpr auto smoke = R"(fn main() -> i32
    let value: i32 = 2 + 2
    if value != 4 then
        return 1
    end if
    println("Smoke test passed")
    return 0
end fn
)";

  starter_project starter;
  starter.entry = language == "ny" ? "src/main.ny" : "src/main.matrix";
  starter.files.emplace_back(starter.entry, language == "ny" ? ny_main : language == "matrix" ? matrix_main : mixed_main);
  if (language == "mixed") starter.files.emplace_back("src/greeting.ny", greeting);
  starter.files.emplace_back("tests/smoke.ny", smoke);
  starter.files.emplace_back("nil.project.json",
      serialize_project_document(starter_manifest(artifact, starter.entry, "src", "build"), "json"));
  auto smoke_manifest = starter_manifest(artifact + "-smoke", "smoke.ny", "../src", "../build/tests");
  smoke_manifest.object.erase("analysis");
  starter.files.emplace_back("tests/nil.project.json", serialize_project_document(smoke_manifest, "json"));
  starter.files.emplace_back(".gitignore", "build/\n.antimatter/build/\n");
  starter.files.emplace_back("README.md", "# " + name + "\n\nThe project entry point is `" + starter.entry +
      "`. The tests directory contains a separate smoke project.\n\n"
      "Run these commands from the project folder with the NIL SDK tools on PATH.\n\n"
      "```sh\nnilbuild check\nnilbuild build\nnilbuild run\n"
      "nilbuild run --project tests/nil.project.json\n```\n");
  return starter;
}

} // namespace nilbuild
