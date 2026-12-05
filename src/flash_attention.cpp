#include "flash_attention/flash_attention.hpp"

namespace flash_attention {

#define FLASH_ATTENTION_INSTANTIATE(T)                                                  \
  template void forward_into<T>(const T*, const T*, const T*, T*, T*, int, int, int,  \
                                const AttentionOptions&, TileStats*);                 \
  template ForwardResult<T> forward<T>(const T*, const T*, const T*, int, int, int,  \
                                        const AttentionOptions&);                     \
  template ForwardResult<T> forward<T>(const std::vector<T>&,                          \
                                        const std::vector<T>&,                         \
                                        const std::vector<T>&, int,                    \
                                        const AttentionOptions&);                     \
  template void backward_into<T>(                                                      \
      const T*, const T*, const T*, const T*, const T*, const T*, int, int, int,      \
      const AttentionOptions&, T*, T*, T*, T*, TileStats*);                           \
  template BackwardResult<T> backward<T>(                                              \
      const T*, const T*, const T*, const T*, const T*, const T*, int, int, int,      \
      const AttentionOptions&);                                                        \
  template BackwardResult<T> backward<T>(                                              \
      const std::vector<T>&, const std::vector<T>&, const std::vector<T>&,            \
      const std::vector<T>&, int, const ForwardResult<T>&,                           \
      const AttentionOptions&);

FLASH_ATTENTION_INSTANTIATE(float)
FLASH_ATTENTION_INSTANTIATE(double)

#undef FLASH_ATTENTION_INSTANTIATE

}  // namespace flash_attention
