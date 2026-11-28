# SDK 审查与适配依据

本轮阅读了用户提供目录的官方 Includes、VirtualCpInterface.pdf（FP2284 Rev E，97页）、MultiFluoro/MultiReceptors/RadPanelTest 示例及现有封装。Context7 工具在本会话不可用；厂商本地资料作为接口依据。未从网上推断设备参数，未运行供应包内的工具或连接真实硬件。

发现与处理：

| 级别 | 问题 | 本库处理 |
|---|---|---|
| P1 | 旧封装将裸帧缓冲跨线程外传，下一帧覆盖后失效 | 复制到独立只读 shared_ptr，队列限制帧数及字节数 |
| P1 | 模板覆盖缺少身份验证和回退 | 模板包验证、先备份、SDK读回验证、失败回退/保留备份 |
| P1 | 字符串长度与函数指针签名容易不匹配 | 官方头文件 decltype；双输出版本多字符串缓冲等长且4096字节 |
| P1 | 有限记录结束后显示/抓取计数与序列计数可能不同 | 实时使用 SLivePrms，有限采集停止后以 SSeqStats 核对；测试 DLL 特意让两者不同且拒绝采集中查询stats |
| P1 | 缺失校准时 get_correction_settings 返回错误，若直接令连接失败则无法开始校准 | 连接/查询不要求校准存在；采集验证校正，修改校正允许读取有效的请求结构 |
| P2 | 触发旧实现空返回成功，软件触发函数本身标为N/A | 连续模式外部UserSync；RAD握手；其余返回Unsupported |
| P2 | 将模式编号、增益、Binning、曝光时间混为一谈 | 元数据分开；模式属性匹配校验；不支持曝光独立设置 |
| P2 | 序列缓冲不足时 SDK 可能返回较小分配值 | 采集前按字节预算检查，不能满足目标则拒绝，不静默截短 |
| P2 | 旧示例与声明不一致并依赖缺失的 Public.h 等 | 重写独立公共接口和可安装示例，不复制旧业务实现 |

VCP 文档关键对应：p24 `get_dll_version`；p31-35 `offset_cal/open/put_image`；p49-52 帧率与同步；p56 `get_image`；p63-72 Fluoro序列、记录及状态；官方 MultiFluoro 的 gain_cal_prepare → PREPARE → ReadyForPulse → VALID_XRAYS 流程。

采集/校准特殊模式（动态增益、Tomo、RAD gain）不会按标准 Fluoro 协议执行。本轮重点交付 4343HE 标准连续模式工作流和标准 RAD 软件采集；特殊模式显式拒绝，不伪造成功。没有真实设备证据时，不宣称外部触发时序、吞吐量或校准图像质量已经验收。

## 审阅输入标识

厂商 VirtCp64.dll 文件版本：`VCP L08 2.6.2 (DETACHEDHEAD.8e2f58a)`，2021-12-11 Release build。

| 文件 | SHA-256 |
|---|---|
| Includes/HcpFuncDefs.h | `C1258313F90A47B437BBB973D06521C33D21048D61354FC0B763C21C88A45268` |
| VirtCpRel64/VirtCp64.dll | `699F532499311D6F75B829414EB768FB6066FB0A456474A653B7AC9535D9930A` |
| VirtualCpInterface.pdf | `FDF9F6A8513EC53BD8B45777E282FF80521CEFBAECDE05A23CC67E3B5C39435B` |

文件仅作为外部开发依赖，未加入仓库或安装包。API采用本机实测头文件编译，但加载真实 DLL 的连接、驱动匹配仍须真机验收。
