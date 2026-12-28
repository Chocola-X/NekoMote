# OpenGL 版本选择

播放器、X11 和 Wayland layer-shell 壳共用启动选项。没有已保存的后端偏好时，
省略 `--backend` 等同于 `--backend opengl`。已有配置中的 `"backend": "opengl"`
自动使用新策略。命令行覆盖本次选择，`--save-config` 保存用户选择，在其他设备上重新协商。

| 参数 | 请求的上下文 |
| --- | --- |
| `opengl` | 依次尝试 `opengl33` → `gles3` → `opengl2` → `gles2` |
| `opengl33` | 桌面 OpenGL 3.3 Core |
| `gles3` | OpenGL ES 3.0 |
| `opengl2` | 桌面 OpenGL 2.0，覆盖 2.1 设备 |
| `gles2` | OpenGL ES 2.0 |
| `vulkan` | 显式选择 Vulkan 1.0，需构建时启用 |

```bash
nekomote_player --assets /path/to/assets
nekomote_player --assets /path/to/assets --backend gles2
nekomote_x11 --assets /path/to/assets --backend opengl2
nekomote_layer_shell --assets /path/to/assets --backend gles3
```

自动选择优先使用现代 GL 路径，只有无法创建对应上下文时才尝试下一项。
不会自动启动 Vulkan。显式版本只请求该 API 和版本，驱动可以返回更高的兼容版本。
日志中的 `version=` 显示实际版本，渲染器按实际上下文选择着色器。选卡核验、
FBO 能力、着色器、资产加载及绘制错误直接报告。没有单独的 `auto` 参数。

- `nekomote_preview` 支持表中的 GL 选项。GNOME 45+ 可在偏好页选择。
- Plasma 5/6 的 OpenGL 模式使用 Qt Quick 当前上下文，不改变桌面图形设置。
  Qt Wayland 提供 GLES 3.x 时继续使用 [C17 的 GLES 3 路径](wayland-compatibility-2026-10-13.md)。
  外部 C ABI 宿主自行创建上下文，原有生命周期和 ABI 不变。
- 播放器与预览器使用 GLFW/EGL，Wayland 壳使用 EGL。X11 壳使用 GLX，
  GLES 需对应的 GLX ES profile 扩展。仅有 EGL 的 GLES 驱动可先用播放器验证。
  本次保留项目现有的 Linux 构建依赖。

## 能力边界

GL 2.x 需要 `GL_ARB_framebuffer_object` 或 `GL_EXT_framebuffer_object`。
GLSL 1.10 与 GLSL ES 1.00 共用属性绑定、全屏三角形缓冲、单通道字体和普通 2D 图集。
GLES 2.0 要求片元 highp 浮点，使用预分配的 16 位索引暂存区，最大顶点索引为 65535。
桌面 GL 保持 32 位索引。保护色合成要求 RGBA8 和每个 RGB 通道五位的遮罩附件。
GL 2.x 与 GLES 图集按 2 的幂补齐，采样限制在裁切区域内，补齐尺寸须满足 GPU 纹理上限。
不支持的能力会显式报错。

## 复测

```bash
ctest --preset dev -R 'renderer_(gl2|gles|gpu)|host_gpu_selection|player_launch'
MESA_GLES_VERSION_OVERRIDE=2.0 build/dev/bin/nekomote_player \
  --assets /path/to/assets --backend gles2 --mute --no-save --capture-ui ui.png --ui-open
MESA_GL_VERSION_OVERRIDE=2.0 MESA_GLES_VERSION_OVERRIDE=2.0 \
  build/dev/bin/nekomote_preview --hidden --frames 1
```

Mesa 版本限制仅用于诊断。旧版 GPU 测试若实际获得 3.x 或更高版本会标记跳过。

## 2026-12-26 本机验证

基线 `7b14111` 加本次变更。Debian 12、KDE/X11、Ryzen 3 2200U、Radeon Vega 3、
Mesa 22.3.6、GCC 12.2。通过进程内 Mesa 环境变量限制 API 版本，未在旧芯片上实测。
素材用 NekoMoteAssets 0.7.1，路径由命令行传入。启用 Vulkan、X11、layer-shell、
GNOME 45 的 dev 构建通过。使用私有 PulseAudio 空输出和英文工具输出运行 CTest，
292 项通过，1 项因缺少原始解包模型跳过。另用私有音频服务验证断开和恢复。

- 限制桌面 GL 为 2.0 时，默认启动可选到 GLES 3.0。再限制 GLES 为 2.0 时选到 GL 2.0。
  隐藏 ARB FBO 后仅用 EXT FBO 的 chocola 第 60 步截图也与 GL 3.3 一致。
  桌面 GL 限为 1.5 且 GLES 限为 2.0 时选到 GLES 2.0。显式 `opengl33` 在 GL 2.0 环境报错。
- Release/LTO 预览器以 `--hidden --frames 1 --playback --scale 0.57 --random-seed 1`
  截取 800×1080 画面。使用 `--asset` 指向 chocola/date-a、vanilla/yukata、maple/casual
  的 model.nkm，分别跑 `--steps 0` 和 `--steps 60`。以 GL 3.3 为对照，GL 2.0、GLES 3.0
  各 6 帧 RGBA 完全相同。GLES 2.0 的 maple 两帧各有 1 个像素相差 1/255，其他 4 帧一致。
- Debug 播放器用相同模型、步数和 seed，`--fit --transparent` 对比 GLES 2.0 和桌面 GL。
  chocola 初态 1 个像素蓝通道相差 1/255，其余 5 帧一致。另测 960×540 角色、背景和
  打开的面板，截图一致。
- 在 Xvfb + KWin X11 和虚拟 KWin Wayland 下，llvmpipe 分别经 GLX 和 EGL 运行独立壳。
  使用 `--backend opengl --frames 3 --global-gaze off --ui-open --no-session-pause`，
  输出 800×600。各壳 GL 2.0、GLES 3.0 和桌面 GL 基准的客户端 RGB 一致。
  GLES 2.0 在 X11 有 9 个通道值、Wayland 有 8 个通道值相差 1/255。
  未验证合成器最终输出、真实 Plasma 插件、GNOME Shell 扩展运行或长时间驻留。

### 固定帧采样

Release/LTO 预览器使用上述 chocola/date-a 第 60 步，`--benchmark 600` 替代截图，
预热 120 帧，关闭垂直同步，隐藏窗口。统计固定帧 render + swap 调用的 CPU 墙钟耗时。
进程 CPU 时间和峰值 RSS 来自 wait4，包含加载和退出。每种模式单次运行。

| 上下文 | P50 / P95 / P99（ms） | 进程 CPU（秒） | 峰值 RSS（KiB） |
| --- | --- | ---: | ---: |
| GL 3.3 | 1.300 / 4.226 / 5.308 | 0.795 | 122340 |
| GLES 3.0 | 1.403 / 3.632 / 5.326 | 0.808 | 124448 |
| GL 2.0 | 1.356 / 4.789 / 6.198 | 0.840 | 124320 |
| GLES 2.0 | 1.212 / 2.598 / 4.129 | 0.742 | 124624 |

每 50 ms 读取进程 fdinfo，四次单个 DRM fd 的 `drm-memory-vram` 采样峰值均为
1128 KiB。核显还使用共享内存，此值不能代表全部 GPU 内存。未测功耗、实际呈现帧率、
设备线程分配或整套壁纸开销，不据此推断性能提升。
