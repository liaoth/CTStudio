# 设备库维护规则

遵循根AGENTS、执行契约与各库SDK_REVIEW/API/HARDWARE_ACCEPTANCE。厂商类型只在后端实现出现，Core/Qt/CT适配层分离；真实设备测试必须由用户在安全条件下明确授权。

默认模拟或Fake SDK测试，不注册系统COM、不出束、不连接真实设备。不把通信丢失解释为已关束，不把SDK可编译解释为硬件验证通过，不把真实错误静默转换为模拟设备。

SDK头文件、TLB、DLL和设备/校准配置留在外部本机路径，不进Git、不自动安装。测试DLL只属于测试目标；必须验证线程归属、取消/超时、缓冲所有权和清理。独立包变更需验证find_package consumer，不只验证CTStudio链接。
