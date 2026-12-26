# TrafficMonitor-Start11Bind

> 让 [TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor) 的任务栏窗口贴着 Start11 的开始按钮放（左/右可选），顺带修掉「任务栏一刷新，任务栏上的信息就消失」。

做成 **TrafficMonitor 插件**，不改主程序 `TrafficMonitor.exe`——官方更新后插件照样生效，不用重打补丁。

![效果](docs/效果图.png)

## 它解决什么

Start11 接管任务栏绘制之后，TrafficMonitor 的任务栏窗口会被摆到任务栏中间（默认位置），和开始按钮之间空一大截；重启资源管理器、关掉任务栏上的程序、豆包更新之后重启，窗口还会被 Start11 绘制的 `SDTaskbar` 盖住，表现为「信息突然没了，手动重开一次任务栏窗口才回来」。

这个插件做两件事：

1. **定位**：把任务栏窗口钉在开始按钮旁边，方向（右/左）和偏移量可调，每 200ms 校正一次；
2. **防消失**：发现窗口被 `SDTaskbar` 压到后面了，就把它重新插回上面。

## 安装

1. 打开 TrafficMonitor 的安装目录（`TrafficMonitor.exe` 所在目录）；
2. 把 `Start11Bind.dll` 放进 `plugins\` 子目录（没有就新建一个）；
3. 重启 TrafficMonitor；
4. 右键托盘图标 → **选项 → 插件管理**，列表里能看到「Start11 开始按钮绑定」，选中它点**设置**。

卸载：退出 TrafficMonitor，删掉 `plugins\Start11Bind.dll`，再启动。

## 设置项

| 项 | 说明 |
|---|---|
| 绑定开关 | 勾上才接管定位，取消就交还给主程序 |
| 右侧 / 左侧 | 贴开始按钮的哪一边。「左侧」是给开始按钮不在最左边（任务栏图标居中、右对齐）的情况准备的；按钮贴着屏幕最左边时左侧没有空间 |
| 偏移 | 0 = 紧贴开始按钮，范围 −500 ~ +500 像素（96 DPI 基准，高 DPI 下按比例放大）。正数朝选定方向外侧移动，负数往回收 |

拖滑块时任务栏上的位置实时跟着动，滑块上方那行字会跟着变（`从开始按钮右侧向外 129 像素` / `从开始按钮右侧向回收 30 像素` / `紧贴开始按钮右侧（不偏移）`）。

配置文件：`%APPDATA%\TrafficMonitor\plugins\Start11Bind.ini`

```ini
[general]
bind=1
side=1      ; 1 = 右侧，-1 = 左侧
offset=129  ; -500 ~ 500
```

运行日志：`<程序目录>\plugins\Start11Bind.log`，排查完可以随时删掉，不影响运行。

## 自己编译

前置：

1. Visual Studio 2022（或 Build Tools 2022）+ C++ 工作负载；
2. 从 TrafficMonitor 源码里拿插件接口头：把 `src/include/PluginInterface.h` 复制到本仓库的 `include\` 目录（该头文件版权属 TrafficMonitor 作者，未随本仓库分发）。

然后：

```powershell
.\build.ps1
```

脚本会自己用 `vswhere` 找 `vcvars64.bat`，也可以手动指定：

```powershell
.\build.ps1 -VcVars "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
.\build.ps1 -IncludeDir "D:\src\TrafficMonitor\src\include"
```

产物是本目录下的 `Start11Bind.dll`。

## 实现要点（改代码前先看这段）

- **任务栏窗口不是任务栏**。它是带 `WS_POPUP` 的顶层窗口，`GetParent`/`GetAncestor` 拿到的是 TrafficMonitor 的隐藏主窗口，不是任务栏。必须显式 `FindWindowW(L"Shell_TrayWnd", nullptr)`。
- **`SetWindowPos` 用的是父窗口客户区坐标**。任务栏窗口挂在 `Shell_TrayWnd` 下面，要把目标屏幕坐标 `ScreenToClient` 之后再设，否则 y 会跑到屏幕外（屏幕 2100 → 客户区 12）。
- **锚点别只认 `SDTaskbar` 左边缘**。图标左对齐时它确实等于开始按钮右边缘，但图标一居中它就固定不动了。现在用 UI 自动化（UIA）读「开始」按钮的真实矩形：两者相差 ≤5px 就用 `SDTaskbar`（更精确、鼠标悬停不抖），差得多才信 UIA。
- **UIA 千万别每秒对整条任务栏做 `FindAll`**。那是跨进程把整棵控件树拉一遍，实测会把 explorer 拖到反复崩溃。正确姿势：独立线程 `FindFirst` 找到元素后一直复用，每 2 秒只读它的 `BoundingRectangle`，元素失效才重建。
- **插件线程必须套 SEH**。插件跑在 TrafficMonitor 进程里，自己抛访问冲突会连带把主程序崩掉（实测 `0xC0000005`）。`WorkerLoop` 和探测线程的循环体都包了 `__try/__except`，出错只写日志、丢缓存、1~2 秒后重试。
- **别在主线程里碰资源管理器的窗口**。`EnumChildWindows` + `GetWindowText` 是跨进程同步消息，资源管理器一忙，设置对话框就卡死。对话框只改预览数值，真正挪窗交给后台线程。
- **后台线程启动要 `Sleep(2500)`**。插件加载阶段主线程阻塞在 `OnInitialize` 里，这时候让新线程去动本进程窗口会双方互等死锁。
- 跨线程 `SetWindowSubclass` 必定失败（返回 0），所以没有子类化，全靠轮询校正。
- 跨进程句柄能缓存就缓存（任务栏窗口、`SDTaskbar`），`IsWindow` 失效才重新枚举。

## 兼容性

- 只测过 TrafficMonitor 1.8.6 + Start11 v2 + Windows 11 26H1（26100）。插件 API 版本 8。
- 没装 Start11 时插件不会做任何事（找不到 `SDTaskbar` 就不接管）。
- 与「守护服务」之类的方案互不影响。

## 双端同步

GitHub 与 Gitee 各放一份镜像，内容始终一致：

- GitHub：<https://github.com/vuens/TrafficMonitor-Start11Bind>
- Gitee：<https://gitee.com/vuens/TrafficMonitor-Start11Bind>

只改源码或文档时，用仓库里的 `publish.ps1` 一次推两端（会先自动提交，再推 GitHub、推 Gitee，最后核对两边 HEAD 是否相同）：

```powershell
.\publish.ps1 -Message "修 xxx"      # 自动编译 + 提交 + 双端推送
.\publish.ps1 -NoBuild              # 源码没动、只改文档时
```

要结果码 `result=pushed-both` 才算成功；`github-failed` / `gitee-failed` / `gitee-unverified` 都表示另一边没跟上。

## 许可

本仓库代码 MIT，见 [LICENSE](LICENSE)。

TrafficMonitor 版权归 Zhong Yang，Start11 是 Stardock 的商业软件。本项目与两者均无隶属关系，只是第三方插件。
