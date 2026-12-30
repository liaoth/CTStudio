# `ctstudio-recon-session/v1` 最小可读样例与测试夹具

本目录提供与 [recon_session_v1_protocol.md](../../../docs/contracts/recon_session_v1_protocol.md) 完全一致的最小可运行样例，供采集机 A、B 端接收服务与重建核心三方联调对齐，同时直接被 `CtReconTest` 单元测试加载校验。

## 样例清单

1. **`tx_offset_cbct_minimal/`**
   - 场景：4343HE `2x2` Bin 模式、TX 带动 TR 正向偏置（`txCenterMm=120.0`, `txActualMm=145.0`, `txSignToDetectorU=+1`）、带 `flipX=false` 与 ROI 裁剪的 4 帧最小 CBCT 会话。
   - 包含真实 `8×8 UInt16` 冻结暗/平场与 4 张 `.raw` 投影及完全匹配的 `byteLength`、`sha256`、`scanSessionSha256`、`committedLogSha256`。
2. **`helical_minimal/`**
   - 场景：4343HE `1x1` 模式、向上螺旋（`Upward`）、显式声明 `szOriginMm` / `dzOriginMm` 初始差（保留 `dz - sz = +12.5 mm`）、`zReferenceConvention = "FirstFrame"` 与可信实测位姿的 4 帧最小螺旋会话。
   - 包含真实 `8×8 UInt16` 投影与完整校验摘要。

> 说明：夹具中的 `validationPolicy` 容差数值仅用于自动化测试验证，**不是**具体设备的默认标定值；真实设备参数应由现场几何标定后写入 `geomCalibVersion`。
