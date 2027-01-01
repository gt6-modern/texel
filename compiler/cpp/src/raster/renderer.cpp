#include "raster/renderer.h"

namespace texel {

Raster Renderer::render() const {
  // 必须写全限定名：类内 render() 隐藏了命名空间作用域的 texel::render。
  return texel::render(doc_);
}

}  // namespace texel