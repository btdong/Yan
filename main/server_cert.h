// β 脱敏版：不内置任何特定站点的证书。
// extern 声明保留是为了不破坏既有 include；变量本身为空串且无人使用。
#pragma once

namespace yan {

extern const char kServerCertPem[];

}  // namespace yan
