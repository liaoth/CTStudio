# WorkbenchKit维护规则

公开接口在include/workbench，命名空间workbench。框架禁止依赖src内CT图像/设备/采集类型、CT专用颜色及文案。命令ID关联同一个QAction，模块编译时注册，不新增运行时DLL插件框架。

两层ADS隔离必须保持。布局恢复先验证并准备，再应用；失败保留原工作区。焦点外框跟随Dock而非过期区域，WindowActivate不能在每个子控件上重选区域；叠放/布局完成后合并刷新，不占布局、不拦截鼠标。

公开契约变更同步接口登记、MODULE_GUIDE、模板和安装consumer。不要复活旧MainWindow/ImageWorkspaceManager或另建重复搜索/主题/停靠实现。
