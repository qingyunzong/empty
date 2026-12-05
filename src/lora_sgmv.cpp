// The library is header-only by design so it can be embedded directly into an
// inference engine translation unit. This translation unit exists to give the
// CMake static-library target an object file and a single, stable version
// symbol to link against.
#include "lora_sgmv/adapter_pool.hpp"
#include "lora_sgmv/disk_store.hpp"
#include "lora_sgmv/scheduler.hpp"
#include "lora_sgmv/sgmv.hpp"
#include "lora_sgmv/types.hpp"

namespace lora_sgmv {

const char* library_version() {
    return "1.0.0";
}

}  // namespace lora_sgmv
