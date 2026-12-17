# VirtualTouchBridge

面向 Android Root / Magisk 环境的虚拟多点触控桥接与悬浮准星光标系统，支持将 USB / 2.4G 物理鼠标或 PC 端 TCP 指令转换为高精度虚拟触摸输入，并在多屏与镜像环境下提供低开销、防卡死的显示与坐标适配能力。

## 核心特性

- **虚拟多点触控 (`uinput` + `INPUT_PROP_DIRECT`)**：创建直触屏设备（默认 `generic-touchscreen`），消除普通鼠标注入带来的原生指针样式及右键误触问题。
- **物理鼠标接管与中键一键透传 (`BTN_MIDDLE`)**：
  - 自动探测 `/dev/input/event*` 中的物理鼠标并支持热插拔自动重连（`500ms` 轮询）。
  - **触控模式 (`touch`)**：通过 `EVIOCGRAB` 独占物理鼠标，左键按住/拖动/点击映射为触摸事件，滚轮映射为滑动手势。
  - **原生透传模式 (`passthrough`)**：按鼠标中键松开时真实调用 `ioctl(..., EVIOCGRAB, 0)` 释放独占并隐藏准星，把物理鼠标还给 Android 原生系统或 OTG 键鼠映射软件；再次按中键即可无缝切回。
- **跨屏 Top-Z 悬浮准星 (`VTouchCursor`)**：
  - 使用 `SurfaceControl` 在所有活动显示层（主屏、投屏/Scrcpy 虚拟屏）置顶绘制矢量准星，不受 `isTrustedOverlay` 悬浮窗遮挡；按住时自动变色指示。
  - 支持闲置自动隐藏（默认 `5` 秒无操作隐藏，可通过 `IDLE_HIDE_SEC` 调整或关闭）。
- **低开销 `DisplayManagerGlobal` 同步与自适应坐标映射 (`auto` / `system` / `direct`)**：
  - 通过反射 `DisplayManagerGlobal` 直接获取显示拓扑与屏幕旋转（约 `1.5s` 检查一次），彻底摆脱高耗时的 `dumpsys SurfaceFlinger` 子进程轮询，并支持约 60Hz 的高频鼠标/光标事务合并。
  - 提供 `system`（按 Android `wm size` letterbox viewport 映射）与 `direct`（按完整 raw 轴范围映射，兼容直接 `EVIOCGRAB` 虚拟触摸节点的脚本/菜单，如 ImGui），支持 `auto` 模式每 `250ms` 自动识别或配置固定。
- **安全可逆的 `dumpsys display` 缓存守卫 (`v1.5.4`)**：
  - Magisk 模块通过 `/system/bin/dumpsys` 包装脚本，**仅在守护运行且为单参数 `dumpsys display`** 时返回静态快照缓存；其余所有 `dumpsys` 子命令以及停用模块状态均原样透传。
  - 缓存具备 `10s` 陈旧锁自动回收与 `timeout 5` 超时保护；当 `VTouchCursor` 检测到活动显示列表（含虚拟镜像屏）或分辨率/旋转变化时自动失效缓存。
  - 安装脚本（`customize.sh`）在目标设备本地自动备份原生二进制为 `dumpsys.vt_real`，安装包内不硬编码特定机型 ROM 的系统文件。
- **Magisk 开机自启 + Action 按钮随手开关**：
  - 支持 `late_start` 阶段自启（`service.sh`），同时支持在 Magisk App 中点击「执行 (Action)」手动启停，并在停止/卸载时可逆恢复物理触控驱动绑定。

---

## 目录结构

```text
VirtualTouchBridge/
├── src/
│   ├── vtouch_daemon.c        # 核心 C 守护进程：uinput 触摸、鼠标采集、TCP 服务、坐标映射
│   ├── VTouchCursor.java      # app_process Top-Z 跨屏悬浮准星、旋转监听与 dumpsys 缓存失效
│   └── evgrab_probe.c         # evdev EVIOCGRAB 调试与事件探测工具
├── magisk/
│   ├── action.sh              # Magisk Action 按钮及 start/stop/toggle 控制入口
│   ├── service.sh             # Magisk late_start 开机自启脚本
│   ├── customize.sh           # 安装脚本：权限设置、默认配置生成、动态提取 dumpsys.vt_real
│   ├── uninstall.sh           # 卸载清理与触控驱动恢复
│   ├── module.prop            # 模块元数据（v1.5.4）
│   └── system/bin/dumpsys     # 仅针对单参数 display 且服务激活时的缓存包装器
├── build.ps1                  # 使用 Android NDK + JDK + Android SDK d8 编译二进制与 .dex
├── build-magisk.ps1           # 打包规范 LF 换行后的 Magisk 安装包到 dist/
├── run-bridge.ps1             # 开发/调试阶段直接推送并启动的 PowerShell 脚本
└── pc_sender.py               # PC 端 TCP 客户端（支持 --ping 与可视化模拟触控板 --gui）
```

---

## 编译与打包

需要以下本地工具链（可在 `build.ps1` / `run-bridge.ps1` 中按本机路径调整）：
- **Android NDK**（默认配置 `android-ndk-r27c`，`aarch64-linux-android29-clang`）
- **JDK 17**（`javac`）与 **Android SDK Build Tools 34 / Platform 34**（`android.jar`、`d8`）
- **Python 3**（用于生成 `ZIP` 及运行 `pc_sender.py`）

```powershell
# 1. 编译 vtouch_daemon、evgrab_probe 与 vtouch_cursor.dex
powershell -ExecutionPolicy Bypass -File .\build.ps1

# 2. 生成 Magisk 模块压缩包（dist\vtouch_bridge_v1.5.4.zip）
powershell -ExecutionPolicy Bypass -File .\build-magisk.ps1
```

---

## 安装与配置

### Magisk 模块安装
```powershell
adb push .\dist\vtouch_bridge_v1.5.4.zip /data/local/tmp/
adb shell "su -c 'magisk --install-module /data/local/tmp/vtouch_bridge_v1.5.4.zip'"
```
重启设备使 Magisk 挂载生效。模块首次安装会自动创建配置文件 `/data/adb/vtouch_bridge.conf`，重新刷写升级时会保留已有配置。

### 配置文件说明 (`/data/adb/vtouch_bridge.conf`)

| 配置项 | 默认值 | 说明 |
|---|---|---|
| `WIDTH` / `HEIGHT` | `1080` / `2640` | 虚拟触摸屏原生轴分辨率 |
| `BUS` | `"i2c"` | uinput 总线类型（`i2c` / `usb` / `virtual`） |
| `PORT` | `39393` | 守护进程本地 TCP 控制端口 (`127.0.0.1`) |
| `MOUSE` | `"auto"` | 鼠标输入节点：`auto` / `off` / `/dev/input/eventN` |
| `SENSITIVITY` | `"1.5"` | 物理鼠标灵敏度倍率 |
| `VIEWPORT` | `"0,360,1080,2280"` | `system` 坐标模式下的物理有效视口 (`x0,y0,x1,y1`)；无 letterbox 留空 |
| `AUTO_ROT` | `1` | `1` 开启根据主屏方向自动旋转映射 |
| `CURSOR` | `"overlay"` | 光标形式：`overlay`（Top-Z 图层）/ `stylus`（虚拟悬停笔）/ `both` |
| `CURSOR_PORT` | `39394` | `VTouchCursor` 本地 UDP 端口 |
| `CURSOR_SIZE` | `36` | 准星边长（像素） |
| `IDLE_HIDE_SEC` | `5` | 鼠标静置自动隐藏光标秒数（`0` 表示不自动隐藏） |
| `START_MODE` | `"touch"` | 启动初始模式：`touch`（虚拟触控）/ `passthrough`（原生透传） |
| `TOUCH_COORDS` | `"auto"` | 坐标模式：`auto` / `system` / `direct` |
| `UNBIND_I2C_DRV` / `DEV` | `"synaptics_ts_i2c"` / `"59-0020"` | 启动时自动解绑的竞争/损坏物理触控驱动（不需解绑可置空） |
| `REBIND_ON_STOP` | `1` | 停用或卸载时是否自动重新绑定物理触控驱动 |

---

## 日常使用与控制协议

- **物理鼠标操作**：
  - **左键**：点按 / 按住拖动
  - **滚轮**：上下滑动页面
  - **中键（松开触发）**：在「虚拟触控模式」与「原生透传模式（真实释放 `EVIOCGRAB`）」之间切换
  - **侧键前 (`BTN_EXTRA`)**：触控模式下强制置顶刷新准星
- **Magisk Action 按钮**：在 Magisk App 模块页点击「执行」，可在运行/停用状态间切换；停用时会自动清理 `dumpsys display` 缓存与激活标记，恢复原生直通。
- **TCP 控制协议 (`127.0.0.1:39393`)**：
  - `P`：查询状态（返回 `OK PONG event=... size=... rot=... mouse=... mode=... grabbed=... coords=...`）
  - `X`：切换 `touch` / `passthrough` 模式
  - `Z`：强制置顶刷新当前光标
  - `D <nx> <ny>` / `M <nx> <ny>` / `U [nx ny]`：归一化触控按下 / 移动 / 抬起 (`0.0 ~ 1.0`)
  - `T <nx> <ny> [ms]` / `S <x1> <y1> <x2> <y2> [steps] [ms]` / `W <delta>`：点击 / 滑动 / 滚轮
  - `R <0|90|180|270>`：手动设定屏幕方向

---

## 排障与绕过说明

- **临时绕过 `dumpsys display` 缓存**：任意命令前加环境变量即可直接调用原始二进制：
  ```sh
  VT_DUMPSYS_RAW=1 /system/bin/dumpsys display
  ```
- **手动触发缓存重建**：若已停用后重新启动并开启投屏，正常会在显示拓扑变化时自动清理；也可执行 `dumpsys display > /dev/null` 立即刷新缓存。
- **快速停用**：在 Magisk 点击「执行」或在设备终端执行：
  ```sh
  su -c 'sh /data/adb/modules/vtouch_bridge/action.sh stop'
  ```
