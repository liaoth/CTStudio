# 离线验收记录

> 本文记录独立库首次交付；“尚未接入/默认关闭”仅描述当时状态。当前CTStudio已通过采集适配层引用该库，见根docs/PROJECT_STATUS.md。历史真机未验收边界仍有效。

日期：2026-11-28。环境：Windows x64、MSVC 19.44.35229、CMake/Ninja、Qt 6.11.0。SDK 编译输入与哈希见 SDK_REVIEW.md。所有测试采用模拟后端或本库测试 DLL，未连接物理探测器，未操作射线源。

| 验证项 | 结果 |
|---|---|
| Debug DLL + 导入库 + Qt adapter + 示例 | 构建通过 |
| Release DLL + 导入库 + Qt adapter + 示例 | 构建通过 |
| Debug / Release CTest | 均 3/3 测试程序通过：Core 24用例、Qt 7用例、SDK契约集成测试 |
| 静态 Release Core（无Qt依赖） | 构建通过，CTest 2/2通过 |
| 无厂商SDK头文件的模拟版（无Qt依赖） | 构建通过，Core测试通过；真实后端明确不可用 |
| 安装包 | DLL、lib、公开头文件、CMake package、CLI/Qt示例及源码、文档；不含SDK/设备配置 |
| 安装包独立示例 Debug / Release | find_package 后独立构建成功；C++单帧/五帧、Qt三帧示例退出码0 |
| Core 独立包依赖 | Core目标不依赖Qt、Widgets、WorkbenchKit或CTStudio类型；公开安装CMake不含源仓库/厂商绝对路径 |
| 真实设备连接、触发、帧率、成像质量和校准效果 | 未执行，需按 HARDWARE_ACCEPTANCE.md 验收 |
| CTStudio主程序接入、完整应用回归 | 本轮范围外，默认开关关闭；未修改应用业务或重建主程序 |

Core覆盖连接失败、非法/重复请求、配置副本隔离、单帧/有限/连续帧、帧所有权、背压溢出、预览丢帧、断线、超时、取消、校准阶段确认、模板验证/失败回退/回退失败、工作线程归属、清理二次异常不终止进程。

Qt覆盖命令结果与错误信号、所属线程、校准进度、有限帧、未消费帧时有界缓存、失败重复start不丢缓存、成功disconnect清除缓存。

SDK契约测试使用测试目录下的 FakeVcp，仅测试构建目标可引用，绝不安装。覆盖：

- 缺失主DLL、依赖DLL、导出符号，连接失败资源清理和每进程会话互斥；
- 官方函数类型与版本双输出缓冲、模式/校准状态查询、配置失败恢复；
- 记录缓冲实际分配不足、总字节预算、finite帧数与记录停止；
- 测试DLL拒绝采集中读取SSeqStats，实时依赖SLivePrms；finite结束后显示计数故意与记录计数不同；
- RAD模拟先得到曝光帧再延迟Complete，get_image提前调用则测试失败；
- offset和交互gain、阶段超时、掉帧与环形覆盖；
- 模板部分写入失败回退、重连持久化、模式重载；
- cal_end成功但后续元数据查询失败，再次连接不回放旧gain覆盖；
- 调用、断开和资源释放在同一SDK工作线程。

安装包独立示例只指向安装目录与Qt安装路径，不读取CTStudio源码或厂商头文件。测试结果不等于厂商SDK硬件兼容性认证。
