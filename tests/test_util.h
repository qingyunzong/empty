#pragma once

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace titan_test {

// Creates a unique temporary directory under $TMPDIR (the dedicated scratch
// directory for this run), falling back to the current working directory.
inline std::string MakeTempDir(const std::string& prefix) {
  const char* temp_root = std::getenv("TMPDIR");
  std::string base = (temp_root != nullptr && *temp_root != '\0')
                         ? std::string(temp_root)
                         : std::string(".");
  std::string pattern = base + "/" + prefix + "-XXXXXX";
  std::vector<char> template_buffer(pattern.begin(), pattern.end());
  template_buffer.push_back('\0');
  char* created = ::mkdtemp(template_buffer.data());
  if (created == nullptr) {
    // Last resort: a unique directory in the cwd.
    pattern = prefix + "-XXXXXX";
    template_buffer.assign(pattern.begin(), pattern.end());
    template_buffer.push_back('\0');
    created = ::mkdtemp(template_buffer.data());
  }
  if (created == nullptr) {
    return "";
  }
  return std::string(created);
}

inline void RemoveAll(const std::string& path) {
  DIR* directory = ::opendir(path.c_str());
  if (directory == nullptr) {
    ::unlink(path.c_str());
    return;
  }
  while (const dirent* entry = ::readdir(directory)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    const std::string child = path + "/" + name;
    struct stat status {};
    if (::lstat(child.c_str(), &status) == 0 && S_ISDIR(status.st_mode)) {
      RemoveAll(child);
    } else {
      ::unlink(child.c_str());
    }
  }
  ::closedir(directory);
  ::rmdir(path.c_str());
}

}  // namespace titan_test
