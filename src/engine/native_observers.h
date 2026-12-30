#ifndef ZEBKIT_ENGINE_NATIVE_OBSERVERS_H_
#define ZEBKIT_ENGINE_NATIVE_OBSERVERS_H_

#include <memory>
#include <string>
#include <vector>

#include "base/files/file_path.h"

namespace zebkit {

class NativeObservers {
 public:
  NativeObservers();
  NativeObservers(NativeObservers&&);
  ~NativeObservers();

  bool Load(const base::FilePath& path, std::string* error);
  bool Start(std::string* error);
  void Report(const char* event, int pid, int id, int version);
  void Stop();

 private:
  struct Entry;
  std::vector<std::unique_ptr<Entry>> entries_;
};

}  // namespace zebkit
#endif
