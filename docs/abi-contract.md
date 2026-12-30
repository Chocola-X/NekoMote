# C ABI 当前契约与验证

当前仅支持 **0.8.0**，入口为 `include/nekomote/abi.h`。开发期不保留旧签名；宿主重新编译。模式与错误码使用 `int32_t`，接受值由常量定义，非法值通过错误结果拒绝。这样 C/C++ 都能安全处理未知整数，不依赖 C++ 枚举的取值范围或编译器 enum 布局。

2026-10-21 X11 / layer-shell 的 Vulkan 壳同样只调用高层壁纸 C ABI：
`create_vk` 借用设备，`set_vk_target` 借用本帧 command buffer/framebuffer，角色、背景与
面板共用 `render_frame/render_ui`。`src/host_vulkan` 为独立呈现帮助代码，不进入核心或
application/ui；拥有 instance/device/surface/swapchain 和提交。所有输入、resize、advance
之前等待上一帧完成；退出先停止设备工作、销毁 wallpaper，再销毁宿主与原生输出。
该次接入没有调整 ABI；限定验收见 [报告](shell-vulkan-2026-10-21.md)。随后配置规范化
0.7.0 增加无图形依赖的启动配置 C 接口。

## 壁纸应用层接口

共享 Controller/UI 与高层 `nekomote_wallpaper_*` 已实现，Plasma 及各适配器调用者均已完成接入。显示修复与隔离包验证见 [说明](plasma-display-fix.md)。宿主只经 ABI 连接共享业务；以下单会话与 renderer 契约同样适用于对应底层接口。

高层壁纸输入使用输出物理像素、左上原点、Y 向下；Qt 壳按逻辑/输出尺寸转换一次。转发左键按下/释放后，由共享 Controller 区分未移动点击与按住左键移动超过 4px 后立即拖动；不再额外对同一次左键按下调用 touch。直接 touch 接口保留给明确的触摸/诊断事件。滚轮在 UI 外围绕指针缩放，右键留给桌面。pointer_move/mouse_button 的 `timestamp_ms` 为采集时的单调毫秒时间，同一实例使用一致时钟，按序传递；当前手势按移动量判定，时间戳仍按宿主单调时钟传入。宿主必须按当前头文件重建，不保留旧签名。`set_render_target` 指定 FBO，角色/背景和 UI 都绘制到此目标；UI 可在输出尺寸晚于加载时延迟初始化。显式 model/session 诊断模式不绘控制面板。创建/加载/绘制/重置/销毁中的 GPU 操作须在其有效 GL 上下文与允许线程执行；CPU 查询不能作为跨线程读写许可。当前其他高层接口的异常/借用寿命边界仍需独立复核，不沿用测试数量宣称全部满足。

`nekomote_wallpaper_set_ui_top_inset` 为宿主顶部面板预留非负输出物理像素，默认值为 0。
它在该实例的串行求值线程调用，支持 UI 初始化前设置，影响控制按钮和侧栏的位置约束。
宿主缩放变化后需重新换算物理像素。`nekomote_wallpaper_pointer_leave` 结束当前模型与 UI
手势，并清除壁纸的悬停状态。

0.8.0 新增 `nekomote_wallpaper_set_gaze_target` / `nekomote_wallpaper_clear_gaze_target`。
这组入口只更新视线，坐标可落在输出之外。共享层在推进时优先选有效的宿主样本，
清除后使用仍在壁纸内的本地悬停；面板接管本地指针时暂停视线。宿主样本不转发
到 UI、点击或拖拽，也不额外请求重绘。暂停或失去输出丢弃样本，恢复后重新提交。
X11 和 layer-shell 启动配置的 `nekomote_launch_options.global_gaze` 使用 0/1，省略时默认开启。

`nekomote_wallpaper_needs_render` 由实例的串行求值线程在处理输入并调用
`advance` 后查询。它覆盖未呈现的输出、角色、背景和 UI 变化，包含动画步和渐变。
上次 `render_frame` 和 `render_ui` 均成功且宿主保留完整画面时，返回 0 可沿用
该图像。宿主每次更换、重建或发现目标失效，都要强制重画，同名同尺寸也一样。
正常播放按 FPS 调度，暂停后可降低轮询频率。仍要处理异步完成、输入、尺寸、
曝光以及呈现重试。绘制 UI 后再次查询可判断面板等动画是否还需继续。UI 动画
时间独立于模型暂停。此查询不代替 Vulkan fence/WSI 生命周期契约。

`nekomote_wallpaper_seconds_until_update` 是可选的调度提示。在成功处理一帧后，
由同一串行求值线程查询。从上次推进的时间点起算，正值给出下一次自动更新前
剩余的秒数。脏帧、加载、渐变、暂停或空句柄等返回 0，继续原有调度。保留完整
输出的宿主可以省略太早的自动请求。下次推进仍须传入完整的实际间隔。输入、
目标失效和呈现重试优先于时间提示。Plasma 在有限帧率下为场景图预留一个
定时器周期，GUI 线程只读单调时钟的原子快照。不限帧仍由窗口交换回调驱动。

`nekomote_wallpaper_fps_limit` 在求值线程读取已保存的帧率限制（0 表示不限帧，错误句柄返回 -1）；GUI 线程只能读取宿主发布的原子快照，不能直接并发查询 Controller。KDE 壁纸 item 依据该值调度更新。

`nekomote_wallpaper_set_output_available(wp, 0/1)` 独立通知宿主输出可用性，
不修改用户暂停状态；非法整数返回 INVALID_INPUT。隐藏时先通知不可用，再调用
`advance(wp, 0)` 排出暂停音频命令，然后停止帧调度。恢复时通知可用并重置宿主的
单调时间基线，避免追赶隐藏时的时间。角色渐变也在 `advance` 中按最多250ms预算
推进，暂停、最小化和输出不可用时冻结；不再由墙钟独立推进。渐变旧实例仅提供画面，
其音频事件不会进入当前实例的设备队列。该通知在同一求值线程调用，GPU销毁顺序不变。

`nekomote_wallpaper_set_config_path` 复制并解析实例自己的配置文件路径，在首次
`set_assets_dir` 开始后不可更换（含失败的扫描尝试）。省略时使用 XDG 配置目录下的
`nekomote/panel.json`；指定后绝不自动回退，不读取资产目录配置。读取不创建目录，已有
不可读、损坏或非普通文件明确失败；保存仅在用户操作时发生，写入失败经既有错误边界
报告。Plasma 按壁纸 UUID 指定路径，独立壳按启动文件指定路径，schema、默认值和保存
时机都在共享应用层，见[配置说明](configuration.md)。

`nekomote_launch_config_load` 创建独立启动配置句柄，可在无显示、无 GPU 的线程上调用。
NULL 路径选择入口默认文件；不存在的文件只生成内存默认值。`values` 返回借用字符串，
有效期到下一次成功 `save` 或 `destroy`；`path` 借用到销毁。`save` 复制输入、验证、原子
写入并更新句柄，失败保留旧文件和句柄值。各句柄由同一串行线程拥有，不共享可变状态。
非法 kind、路径、枚举字符串、尺寸和 schema 显式拒绝，异常不跨 ABI。

后续公共数据和资源ID保持后端无关；现有GL renderer与GL输出目标是GL专属入口，不能通过改名包装成Vulkan目标。GL/Vulkan 设备、输出和 native 同步分别在对应后端契约中定义；CPU业务与UI不接收GL/Vulkan句柄。当前headless/ASan核心路径继续不引入UI GPU或窗口构建依赖。

## 所有权与失败

输入 gaze/touch 均为呈现方向的中心 framebuffer 像素，Y 向下。宿主转换逻辑窗口/DPI 并减去半个画幅，不再翻转 X；session 负责作者触摸区的缩放、放置与镜像逆变换。诊断及本轮验证见 C6 输入交接（已归档）。

- CPU session由一个求值线程顺序调用，不能并发advance/prepare/输入；immutable program可供各自独立的session借用。
- 候选通过 `audio_clips()` 发布只读的 `shared_ptr<const model::AudioBank>`（无声时为空），内部宿主与音频 Device 共享同一份 PCM/RMS；不得保留可变别名。Device 工作线程退出并 join 后才释放其 bank，宿主可保留 bank 以重建设备；引用计数操作不进入音频命令/快照帧路径。此为内部 C++ 所有权约束，不向 C ABI 暴露 shared_ptr，验证见 [语音共享](audio-bank-sharing-2026-10-17.md)。
- model/session_asset 可在 program 编译成功后销毁；program 必须比借用它的 session 活得更久。GPU renderer 与 CPU session 分别拥有资源；renderer 创建、调用和销毁都要求宿主提供同一有效上下文及图形线程。
- 同一壁纸实例的当前/候选/渐变旧模型和背景 renderer 显式共享 GL program 或 VK
  pipeline、layout、renderpass、sampler 等固定资源。几何、descriptor pool/set 和上传池各自独立。
  只读纹理可显式保留。GL 和 Vulkan 在相同尺寸时可共用临时颜色图和遮罩图，
  每次使用前清理所需区域。Vulkan 按录制顺序在同一队列提交，一次只允许一个在途提交。
  共享仅限同一 context/device 与串行图形线程，
  原始 renderer 可先销毁，最后一个 peer 必须在有效 context/device 内释放；重建 GPU
  上下文先清空全部 peers。没有全局缓存或跨设备句柄共享，C ABI 的调用与完成边界不变。
- `render_vertex.h` 定义 C 和 C++ 共用的 `nekomote_vertex`。位置、UV 和直通 RGBA 都是
  `float`，字段次序和 0.8.0 的 C 布局保持一致。C++ 的 `RenderVertex` 也使用这个类型。
  构造顶点时请显式填充四个颜色分量。无着色、完全不透明时使用 `{1, 1, 1, 1}`。
  单独提供头文件给宿主时，请同时提供 `include/nekomote/render_vertex.h`。
- 会话返回的顶点和 32 位索引借用对应会话的几何存储。命令和遮罩仍然逐字段转换，
  使用创建会话或 renderer reserve 时预留的容量。背景与角色的命令存储分开。
  同一几何版本可重复 prepare。触摸命中测试可能在内部刷新几何，宿主需要显式调用
  `nekomote_session_prepare_frame` 发布对应的完整帧，再调用 `nekomote_session_frame`。
  所有借用视图在下一次修改会话时失效。
- 宿主提交的各组数组须在声明长度内可读，直到 `nekomote_renderer_prepare` 返回。
  后续 render 不保留这些指针。首次准备整组混合帧后、以及目标尺寸变化时，需调用
  `nekomote_renderer_resize_output`，为当前合成方式准备中间附件。
- `upload_texture` 输入为紧密排列的 RGBA8，新增 `pixel_bytes` 必须等于 width × height × 4；图像加载后的实际长度由 `nekomote_image_byte_count` 取得。宿主负责保证指针在声明的长度内可读，并保持到同步上传调用返回；后端不保留 CPU 像素指针。图像句柄拥有解码缓冲，销毁时释放映射；模型内部加载裁切不改变此完整 PNG 接口，详见 [C15](texture-cropping-2026-10-12.md)。
- renderer `prepare` 失败后，`render` 明确失败且不绘制旧帧；下一次成功 prepare 恢复。此策略与 resize/upload 的资源操作失败分开：未成功修改的资源不会自动使整个 renderer 永久 fault。
- 复制、预分配和初始化的异常封闭于 C 边界。线程本地诊断使用固定 1024 字节缓冲区，OOM 报告不再分配；过长诊断截断，错误码保留。成功调用不清除此前的错误；需要时显式 `nekomote_clear_error`。
- 帧/字符串/像素的借用有效期以 header 为准；模型推进后查询 frame 不会返回旧的模型帧。背景与模型共用 250ms 时间预算，暂停时均不推进。

## 构建与已验证范围

`NEKOMOTE_BUILD_ABI=ON` 独立于 `NEKOMOTE_BUILD_PREVIEW`。ABI 的函数指针 GL 后端可以编译而不创建上下文、窗口或配置 GLFW/OpenGL 系统库。共享声音服务需要 libpulse ≥16.1 开发包；构建不连接声音服务器。只有 GPU 正例需要显示环境。

```sh
cmake --preset asan
cmake --build --preset asan -j 6
env -u DISPLAY -u WAYLAND_DISPLAY ctest --preset asan
```

asan preset 关闭 preview/player，启用 ABI。`abi_negative_test` 是纯 C 的 NULL/无效 loader/重复初始化失败测试；`abi_synthetic_boundary` 使用仓库的小型合成 fixture、有效程序和会话，检查非法模式999、NaN、尺寸、帧失效、背景和 OOM 诊断。它们不依赖真实模型或显示服务。`abi_test` 为真实资产集成入口；缺少文件时返回77、CTest 明确 Skipped；文件存在但损坏仍失败。

早期边界验证记录在 `build/evidence/integration-2026-10-07/`：独立副本不含 assets/refer，headless + ABI + 无离线工具构建通过，134 PASS、1 个真实资产集成项 Skipped。使用明确的本地已固定依赖缓存，未测试网络重新下载。本段数量只属于当期边界检查，不用于当前完整测试计数。

GPU 负例使用真正的 renderer：纹理长度/尺寸、非法 blend/protection/composition、NULL 非空帧、复制 OOM，失败后白色宿主目标保持白色，重新 prepare 后可绘制。预热后100次 ABI prepare/render 普通 C++ new 为0；合成 CPU session 的120次 advance/prepare/frame/background 查询为0。这些不包含驱动 malloc、初始化、截图或整个 UI 的分配。

## 宿主保留表面时的绘制顺序

普通 OpenGL 宿主可继续用 `nekomote_wallpaper_set_render_target`，默认 FBO 为 0。
每次调用 `render_frame` 都能完整生成画面，宿主无需保存上一次图像。

当宿主能确认取得的颜色缓冲内容时，可以按这些步骤工作。

1. 先转发输入，再 `advance`。若只沿用上次已经显示的整幅输出，按上文的
   `needs_render` 约定跳过绘制，不计入表面帧数。新取得的缓冲即便尺寸和名称
   相同，仍须按真实保留情况处理。
2. 在本次绘制前绑定一次。OpenGL 用 `nekomote_wallpaper_set_gl_surface_target`，
   Vulkan 用 `nekomote_wallpaper_set_vk_surface_target`。都检查返回值。
   `image_age=N` 表示颜色像素完整保留了同一实例 N 个表面帧前的最终结果。
   离屏帧和没有提交画面的回调不参与计数。年龄 1 表示上一帧。
   首次使用、重建、曝光导致内容丢失、被其他绘制改写、呈现失败或无法确认时传 0。
   超过内部记录容量时自动完整重画。只对确认保留的图像使用非零年龄。
3. 执行一次 `render_frame`，如有 UI 则在同一目标追加 `render_ui`。
   宿主应保留包含 UI 的最终颜色像素，不能自行清空或在其上叠画后继续报原年龄。
   OpenGL 绑定的年龄仅用于一次模型绘制。Vulkan 仍须遵守下节的设备同步要求。
4. 只在绘制成功、与呈现一一对应时，才可在提交前调用
   `nekomote_wallpaper_get_surface_damage`。若绘制 UI，请在 UI 之后查询。
   `nekomote_surface_damage` 按值返回至多三个保守矩形，同时覆盖取得的缓冲上
   改写的区域和相对上一次呈现的变化。单位为物理像素。GL 以左下为原点，
   Vulkan 按目标的存储行序。忽略空矩形。若另有缩放、翻转或旋转，宿主需要
   转换坐标或呈现整面。下次 `advance`、更换目标、尺寸变化或设备重置后旧查询失效。
   对未记录的普通目标、尚未完成绘制的目标或空输出指针查询会返回 INVALID_INPUT。

内置 layer-shell 在当前 EGL 显示支持缓冲年龄和增量交换时传递 GL 矩形。
X11 的 GLX 路径只用缓冲年龄恢复图像。独立 Vulkan 壳只在启用
`VK_KHR_incremental_present`、直绘且表面不旋转时提供提示。普通整面交换保持可用。

## Vulkan 后端契约

- `create_vk` 借用宿主的 instance、physical device、device 和 graphics queue；实例只拥有自己的 GPU 资源。颜色格式接受 `VK_FORMAT_R8G8B8A8_UNORM`（37）和 `VK_FORMAT_B8G8R8A8_UNORM`（44），其他格式明确失败。所有 native 句柄必须来自同一有效设备，非空检查不证明 native 句柄合法。
- 所有实例调用在同一求值/图形线程串行执行。宿主须在 `advance`、加载、resize、reset、输入引起资源变更和销毁前等待此前引用实例资源的全部 GPU 工作完成。设备线程共享 queue 时还须按 Vulkan 规则外部串行同步；仅同线程录制并不足以证明 GPU 完成。
- 销毁顺序：停止录制/新提交 → 等待引用壁纸资源的 GPU 工作 → `nekomote_wallpaper_destroy(wp)` → 宿主释放设备/实例。不能先销毁实例后等待 fence。
- 宿主在 `advance` 后设置本帧 `nekomote_vk_target`，检查 setter 的 `nekomote_error`，随后 `render_frame` + `render_ui` 可共享 target。`advance`、输出尺寸变化、GPU reset 使旧 target 失效；宿主提交以后也不得继续使用旧借用目标，下一帧重新设置。失败 setter 会使之前的 target 失效。
- target 借用一个正在录制、处于 render pass 外的 primary command buffer，以及与设备上下文颜色格式兼容的单颜色 framebuffer，sample count 1、attachment 已处于 COLOR_ATTACHMENT_OPTIMAL，render pass 的 LOAD/STORE 和 initial/final layout 同为 COLOR_ATTACHMENT_OPTIMAL。target 正尺寸必须与 `set_output_size` 的当前尺寸一致。 framebuffer 创建使用一个 graphics subpass、color attachment 0，无 resolve/depth；依赖也必须兼容：EXTERNAL→0 为 ALL_COMMANDS/MEMORY_READ|MEMORY_WRITE → COLOR_ATTACHMENT_OUTPUT/COLOR_ATTACHMENT_READ|WRITE，0→EXTERNAL 为 COLOR_ATTACHMENT_OUTPUT/COLOR_ATTACHMENT_WRITE → ALL_COMMANDS/MEMORY_READ|MEMORY_WRITE，两项 dependencyFlags=0。只匹配格式不满足 render pass 兼容性。
- 壁纸绘制自行开始/结束兼容 render pass，仅录制命令。提交、帧完成 fence、输出采样与呈现属于宿主。加载、字形/图标内容变化可执行独立同步上传；不能把录制入口的约束解释为所有接口都不会提交上传。
- `nekomote_wallpaper_set_vk_target` 每帧完整重画，以底部逻辑行作为存储首行，适合离屏目标。屏幕呈现或截图需要翻转一次。`nekomote_wallpaper_set_vk_surface_target` 显式指定存储行序，独立壳通过 `vk_host_c_bind_target` 为直绘交换链选择 `NEKOMOTE_VK_TOP_FIRST`，Qt 的共享图像用 `NEKOMOTE_VK_BOTTOM_FIRST`。两种绑定的借用期相同。
- 首次 `render_frame` 会清理目标或先绘背景，不要求宿主每帧另行清零。UI 在其后保留颜色；未设置有效 target 时绘制返回 RENDERER 错误。
- 当前 result 型高层壁纸入口捕获 C++ 异常，OOM 返回 OUT_OF_MEMORY，其他后端异常返回可检查错误与固定 TLS 诊断。GPU 候选在上传、prepare、resize 成功后才替换当前 GPU owner；背景资源同样先准备后替换。宿主遇到绘制失败须放弃或明确处理本次未提交命令，不能作为成功帧呈现。
- 没有 Vulkan 构建支持时 `create_vk` 返回 NULL + UNSUPPORTED；无效必需指针/颜色格式返回 INVALID_INPUT。setter 在有效 OpenGL 壁纸上返回 UNSUPPORTED。ABI 开发期签名已升级，所有调用者重建，不保留旧签名。

C12 独立复核（2026-10-12）证据位于 `build/evidence/plasma-dual-20261012/abi-validation.json`：ABI CPU CTest 3/3 通过，真实资产项已执行；新增合成 GPU ABI 用例 39 assertions 通过；60 固定步的巧克力、背景和展开面板 GL/Vulkan PNG 完全一致，普通与同步验证未报告错误。修前 Vulkan PNG 重复翻转导致整体倒置，保留 `before-*` 对照；`--ui-open` 现通过共享 `set_ui_open` 实际展开面板。以上不覆盖驱动失败注入或全部型号动态认证。

## 尚未认证

C/GLFW 宿主已经收敛为显式静音诊断工具，G8 确定步 PNG 与 C++ 像素一致；它不代表实际桌面插件，也不承担正式音频服务。Qt Quick和隔离Plasma包已有后续证据，G27部署也已交付；不将它们列为未实现。实际桌面/驱动上下文丢失/多屏/长期及新版完整壁纸ABI仍未最终验收，当前范围见[摘要](review-agents-current.md)。
