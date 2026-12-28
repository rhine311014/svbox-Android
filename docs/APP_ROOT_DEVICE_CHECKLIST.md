# App 级 ROOT 真机验证清单

适用于 `su/` 目录的 App 级 ROOT 功能，目标设备是鸿蒙手机。依据 2026-12-25 的源码整理，**清单里的步骤都还没有在真机上执行过**。

标记：🔴 不通过就停下，后面的结果没有意义；⚠️ 从源码或设计文档推断，尚未验证。

---

## 0. 开始前

- [ ] 手机系统是 HarmonyOS 6.1（API 23）或更高：`compatibleSdkVersion` 是 `6.1.0(23)`，编译目标是 API 26
- [ ] 有华为开发者账号，已完成实名认证
- [ ] 手机打开开发者选项和 USB 调试，连上电脑后 `hdc list targets` 能看到设备
- [ ] 如果要给别人用：已取得 svbox-Android 作者许可（仓库没有许可证文件）

记录：手机型号 ________　系统版本 ________　API ________

## 1. 补齐构建材料 🔴

仓库里不包含下列文件。**最省事的办法是联系作者，请对方提供这些构建产物，同时确认许可。**

| 缺少的内容 | 来源 |
|---|---|
| HarmonyOS SDK（API 26）、hvigor、ohpm、hdc | DevEco Studio 或 Command Line Tools |
| `../svbox/build/svbox`、`payload.bin` | `../svbox/tools/build.py`，需要 ARM64 Linux 或鸿蒙 PC |
| `rootfs14/` | 解开 `redroid/redroid:14.0.0_64only-latest`（arm64） |
| `rootfs/`（Android 11） | `Makefile` 编译音频和相机组件时要用，仓库没写获取方式 |
| `gpu/build_host/`、`gpu/build_guest/` | `gpu/fetch_sources.sh` 取源码，打补丁后编译 |
| 音频、相机、传感器、codec2 组件 | `Makefile` |
| `audio.primary.svbox.32.so` | 打包脚本必需，但 `Makefile` 里没有它的编译规则 |
| `libsvbox_wm_jni.so`、`svbox-wm-agent.jar`、`SvboxHostIme.apk` | `wm_agent/build.py`、`ime_bridge/build.py` |
| `libsvbox_loader.so`、`libsvbox_payload.so` | 仓库里没有脚本生成，见 2.3 |

在 Windows 上编译 GPU 的命令（2026-12-25 验证通过，在 `gpu/` 目录运行；`<SDK>` 是 DevEco 的 `sdk/default/openharmony/native`，`<NDK>` 是 Android NDK r27c）：

```powershell
cmake -G Ninja -S ohos_host -B build_host -DCMAKE_TOOLCHAIN_FILE="<SDK>/build/cmake/ohos.toolchain.cmake" -DOHOS_ARCH=arm64-v8a -DOHOS_STL=c++_shared -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--no-undefined"
cmake -G Ninja -S android_guest -B build_guest -DCMAKE_TOOLCHAIN_FILE="$PWD/android_guest/android_ndk_arm64.toolchain.cmake" -DANDROID_NDK_ROOT="<NDK>" -DCMAKE_BUILD_TYPE=Release
cmake --build build_host
cmake --build build_guest
```

`cmake` 和 `ninja` 用 `<SDK>/build-tools/cmake/bin` 里的，找不到 ninja 时加 `-DCMAKE_MAKE_PROGRAM=<ninja.exe 的完整路径>`。

其余组件在 Windows 上的编译方法（2026-12-25 验证通过）：

- 音频、相机、传感器、codec2：参数照 `Makefile`，编译器换成 NDK 的 `clang`，另加 `--target=aarch64-linux-android30 -mno-outline-atomics`（codec2 用 `android34`，直接链接 `rootfs14` 里的 `libc.so` 和 `libdl.so`）。
- `audio.primary.svbox.32.so`：参数同 64 位音频库，目标改为 `armv7a-linux-androideabi30`，并链接 NDK 的 `libclang_rt.builtins-arm-android.a`。
- binderd、propd、netd：用鸿蒙 SDK 的 `clang`，加 `--target=aarch64-linux-ohos --sysroot=<SDK>/sysroot -static -no-pie`。
- `wm_agent/build.py`、`ime_bridge/build.py`：先把 NDK 的 `bin` 和 JDK 的 `bin` 加进 PATH，把 Android SDK `cmdline-tools/latest/lib/r8.jar` 放到 `wm_agent/.tools/`，把 NDK 的 `lib/clang/18` 放到 `gpu/ndk_sysroot/clang_res/14.0.7`。

四点提醒：

- **项目路径不能含中文**，否则 hvigor 直接报错 `Invalid project path`。`svbox-Android` 和 `svbox` 要一起放在纯英文路径下。
- **在 Git Bash 里编译时要先运行 `export MSYS2_ARG_CONV_EXCL='*'`**，否则 `/system/bin/linker64` 会被改写成 Windows 路径，程序在手机上无法启动。编完用 `llvm-readelf -l` 确认解释器是 `/system/bin/linker64`。
- 脚本写死了鸿蒙 PC 上的路径（`/data/service/hnp/...`、`/tmp`），在 Windows 上不能直接运行。
- 在 Debian 上编译 svbox 时，我需要改用 musl 头文件、去掉其中重复的 `statx` 定义，并加上 `-mno-outline-atomics`。

## 2. 构建

以下命令都在 `svbox-Android/` 目录执行，环境是 ARM64 Linux 或鸿蒙 PC。顺序不能换。

- [ ] **2.1** 生成签名库清单（编译 codec2 时要读它）

  ```bash
  python3 scripts/stage-signed-hsp.py
  ```

  - 必须在 Linux 上运行（可以是虚拟机）。Windows 的 `readlink` 返回反斜杠路径，符号链接条目会丢失而且不报错。
  - `rootfs14/` 用原始镜像直接解包，不要从 Windows 目录复制过去。
  - 2026-12-25 首次生成的结果：1360 个库（630.3 MiB），3765 条清单，25 个补丁目标全部打上，跳过 13 个用不到的库。`injected=0` 是因为那时还没有 `svbox_guest.tar.gz`，做完 2.2 后重新生成时不应再是 0。

- [ ] **2.2** 编译并收集组件，然后重新生成清单，把刚打包的组件也纳入

  ```bash
  make stage-assets SVBOX_DIR=../svbox
  python3 scripts/stage-signed-hsp.py
  ```

  Windows 上不能用 `make stage-assets`，先做完 2.2b，再用下面的命令。它会同时放好 loader 和 payload，所以可以跳过 2.3：

  ```powershell
  python scripts/stage_assets_windows.py --sdk <DevEco 的 sdk/default/openharmony/native>
  ```

  然后把 `svbox_guest.tar.gz` 传到 Linux 重新生成清单，再把 `android14_core/libs` 和两份清单取回。2026-12-25 的结果：1376 个库（634.9 MiB），3797 条清单，`injected=17`。只要改过组件，就要重做这一步，否则手机上用的还是旧组件。

- [ ] **2.2b** 编译 svbox 核心。Windows 上用（路径换成自己的）：

  ```powershell
  python scripts/build_svbox_windows.py --sdk <DevEco 的 sdk/default/openharmony/native> --make <NDK 的 prebuilt/windows-x86_64/bin/make.exe>
  ```

  核心要包含 `vfs_walk.c` 的同名链接缓存修复，回归测试是 `svbox/test/vfs/test_samename_link.py`。

- [ ] **2.3** 放入 loader 和 payload ⚠️。必须在 2.2 之后做，因为 `make stage-assets` 会删除 `libsvbox*.so`

  ```bash
  cp ../svbox/build/svbox       hap/entry/libs/arm64-v8a/libsvbox_loader.so
  cp ../svbox/build/payload.bin hap/entry/libs/arm64-v8a/libsvbox_payload.so
  ```

- [ ] **2.4** 构建手机测试包。先用 debug，出问题时容易查

  ```bash
  python3 scripts/build-phone-local-2in1.py --build-mode debug
  ```

  Windows 上改用下面的命令，会直接产出**已签名**的两个包，并做同样的权限检查：

  ```powershell
  python scripts/build_phone_windows.py --deveco <DevEco Studio 的安装目录>
  ```

  产物：`hap/entry/build/phoneLocal/outputs/phone/entry-phone-signed.hap` 和 `hap/android14_core/build/phoneLocal/outputs/phone/android14_core-phone-signed.hsp`。只改了主程序时加 `--skip-hsp`，不用重打系统库包。

  第一次构建前，先在 `hap/` 目录关联本地依赖，否则 ArkTS 会报 `arkts-no-any-unknown`：

  ```powershell
  ohpm install --all
  ```

  在 Windows 上，可在 `hap/` 目录用脚本里的这两条命令代替：

  ```powershell
  hvigorw assembleHap --mode module -p module=entry@phone -p product=phoneLocal -p buildMode=debug --no-daemon
  ```

  ```powershell
  hvigorw assembleHsp --mode module -p module=android14_core@phone -p product=phoneLocal -p buildMode=debug --no-daemon
  ```

- [ ] 🔴 **2.5** ArkTS 和 C++ 都没有编译错误。2026-12-25 用 DevEco Studio 26.0.1.450（SDK 26.0.1.130）单独编译时已通过，打包时再确认一次，重点看：
  - `SuAccess.ets`、`RootAccessPanel.ets`，以及 `Index`、`AppWindowPage`、`EmulatorWindowPage` 三个页面
  - `su_broker.cpp`、`android_runtime.cpp`、`daemon_manager.cpp`、`napi_init.cpp`

- [ ] 🔴 **2.6** `entry-phone-unsigned.hap` 里有这四个文件（按 zip 打开，看 `libs/arm64-v8a/`）：
  `libentry.so`、`libsvbox_su.so`、`libsvbox_loader.so`、`libsvbox_payload.so`

- [ ] 🔴 **2.7** `libsvbox_su.so` 必须是静态的。下面的命令应当**没有任何输出**：

  ```bash
  llvm-readelf -l -r libsvbox_su.so | grep -E "INTERP|R_AARCH64"
  ```

  如果有输出，`su` 可能无法启动，或者可能被 `LD_PRELOAD` 绕过授权，不要继续。

## 3. 签名和安装

- [ ] **3.1** 在 DevEco Studio 登录华为账号，用自动签名生成调试证书和 Profile。手机版仍需要受限权限 `FILE_ACCESS_PERSIST`，自动签名的 Profile 里已包含。产品必须选 `phoneLocal`，并在 `build-profile.json5` 里引用签名方案（`"signingConfig": "default"`）
- [ ] **3.2** 如果提示包名 `org.svbox.android.phonetest` 不可用，换成自己的包名，并同步修改 `build-phone-local-2in1.py` 里的 `EXPECTED_BUNDLE`
- [ ] **3.3** `entry`（hap）和 `android14_core`（hsp）**用同一套证书签名**
- [ ] **3.4** 两个包一起安装。先进入安装包所在的文件夹，或者写完整路径；用带子目录的相对路径时，`hdc` 会在手机上建出同样的多层目录，导致找不到安装包：

  ```powershell
  hdc shell mkdir -p /data/local/tmp/svbox
  ```

  ```powershell
  hdc file send entry-phone-signed.hap /data/local/tmp/svbox/
  ```

  ```powershell
  hdc file send android14_core-phone-signed.hsp /data/local/tmp/svbox/
  ```

  ```powershell
  hdc shell bm install -p /data/local/tmp/svbox
  ```

- [ ] 🔴 **3.5** 桌面出现“SVBox 手机测试”，能打开

## 4. 先确认原有功能正常

**先不要打开新开关**，否则出问题时分不清原因。

- [ ] 🔴 **4.1** 下载 `14.0.0_64only` 镜像，创建设备，能进入 Android 桌面。镜像要和构建时的 `rootfs14/` 是同一版本
- [ ] **4.2** 安装并打开一个普通应用，能正常使用
- [ ] **4.3** 设备设置里“允许应用申请 ROOT 权限”默认是关闭的
- [ ] **4.4** 记下当前运行模式：________

## 5. 打开 App 级 ROOT 🔴

- [ ] **5.1** 设备设置里同时打开“开启 ADB Root 权限”和“允许应用申请 ROOT 权限”，保存后重启设备
- [ ] **5.2** 在“诊断”页导出完整日志，查看 boot.log 部分：

  | 日志内容 | 含义 |
  |---|---|
  | `appRoot=1` | 通过，继续 |
  | `App root: cannot stage a set-user-ID su ... errno=N` | 鸿蒙不允许在应用目录设置 setuid，**当前方案在这台手机上不可用**，记下 errno |
  | `App root: missing ...libsvbox_su.so` | 安装包里没有 `su`，回到 2.6 |
  | `App root: broker failed to start: ...` | 授权服务启动失败，记下后面的原因 |

- [ ] **5.3** 连接 ADB（端口以设备设置里显示的为准）：

  ```powershell
  hdc fport tcp:5555 tcp:5555
  ```

  ```powershell
  adb connect 127.0.0.1:5555
  ```

- [ ] **5.4** 文件权限和版本正确，应依次输出 `4755 0` 和 `1.0:SVBOXSU`：

  ```powershell
  adb shell "stat -c '%a %u' /system/xbin/su; /system/xbin/su -v"
  ```

  如果 `su` 崩溃（Bus error 或 Segmentation fault），停下来导出日志。手机会同时启用“只读文件映射”和“关闭内联补丁”，这个组合在虚拟机里没有完整测过。

## 6. 授权流程

> **ADB Shell 本身就是 root，直接执行 `su` 不会弹窗，这不算通过。** 下面的命令都先降到应用的 UID 再调用 `su`。

先查一个已安装应用的 UID，后面用它替换 `10123`：

```powershell
adb shell pm list packages -3 -U
```

测试命令：

```powershell
adb shell "/system/xbin/su 10123 -c '/system/xbin/su -c id'"
```

保持 SVBox 在前台，逐项确认：

- [ ] **6.1** 弹窗显示正确的包名、UID 和命令 `id`
- [ ] **6.2** 点“拒绝”：输出 `su: permission denied`
- [ ] **6.3** 10 秒内再试：直接拒绝，不弹窗
- [ ] **6.4** 10 秒后再试，点“仅本次允许”：输出 `uid=0(root)`；再执行一次，仍会弹窗
- [ ] **6.5** 弹窗后等 30 秒不点：自动拒绝；之后再点弹窗按钮，提示请求已失效
- [ ] **6.6** 点“始终允许”：再次执行时不弹窗，直接成功
- [ ] **6.7** 重启 Android 设备后再执行：仍然不弹窗
- [ ] **6.8** 在设备设置里关闭该应用的授权：执行被拒绝。点“移除”：再次弹窗
- [ ] **6.9** “最近请求”里的记录与上面的操作一致
- [ ] **6.10** 卸载该应用：原来的授权不能用于其他应用
- [ ] **6.11** 用一个不存在的应用 UID（如 `19999`）测试：弹窗只显示 UID；选“始终允许”会提示未能保存

## 7. 用真实应用测试

- [ ] **7.1** 装一个 Root 检测应用，点检测会弹窗，允许后显示已获得 ROOT
- [ ] **7.2** 点拒绝时，应用显示没有 ROOT，且不会崩溃
- [ ] **7.3** 在模拟器窗口和独立应用窗口里都能弹窗，而且同一请求只弹一次
- [ ] **7.4** SVBox 切到后台时发起请求：不弹窗，30 秒后自动拒绝（目前设计如此）
- [ ] **7.5** 横屏、竖屏、深色模式下，弹窗和授权列表显示完整
- [ ] **7.6** 以 root 运行应用自带的程序（如 busybox）⚠️。手机限制运行未签名程序，失败不一定是 `su` 的问题，记下报错

## 8. 关闭后恢复原样

- [ ] **8.1** 只关闭“允许应用申请 ROOT 权限”并重启：日志显示 `appRoot=0`
- [ ] **8.2** 两个 ROOT 开关都关闭并重启：Root 检测应用显示没有 ROOT
- [ ] **8.3** 重做 4.1 和 4.2，原有功能不受影响

## 9. Android 里的“ROOT 管理”应用

- [ ] **9.1** 打开“允许应用申请 ROOT 权限”并重启：boot.log 有 `appRoot=1` 和 `mgr=1`，Android 桌面出现“ROOT 管理”
- [ ] **9.2** 能打开，授权列表与 SVBox 设备设置里的一致
- [ ] **9.3** 在里面关闭某个应用的授权：该应用立即被拒绝；点“移除”：下次重新弹窗
- [ ] **9.4** 有请求等待确认时，这里只显示数量，不能批准；批准仍要在 SVBox 弹窗里点
- [ ] **9.5** 关闭 App 级 ROOT 并重启：“ROOT 管理”消失，boot.log 是 `mgr=0`

## 10. 模块

位置：设备设置 → 其他 → 启用模块。说明见 [MODULES.md](MODULES.md)。

- [ ] **10.1** 默认关闭；boot.log 显示 `Modules: off`
- [ ] **10.2** 安装一个只替换 `system/etc/hosts` 的模块并重启：`cat /system/etc/hosts` 是模块里的内容；停用并重启后还原
- [ ] **10.3** 带 `system.prop` 的模块重启后 `getprop` 能看到新属性
- [ ] **10.4** 带 `service.sh` 的模块：日志目录有 `module_<id>_service.sh.log`
- [ ] **10.5** `post-fs-data.sh` 里写 `sleep 60`：约 10 秒后被终止，仍能进桌面
- [ ] **10.6** 开机到一半连续停止两次：第三次开机显示安全模式，能进桌面；关闭安全模式后恢复
- [ ] **10.7** 设备运行时安装带 `customize.sh` 的模块：点“安装并运行脚本”后能看到输出，完成后模块自动启用；重启后脚本生成的文件生效
- [ ] **10.8** 脚本里调用 `abort`：显示失败，模块保持停用，可以再次运行
- [ ] **10.9** 设备停止时安装这种模块：只安装文件；点“运行脚本”提示先启动设备
- [ ] **10.10** 打开“启用模块”，确认 Zygisk 默认关闭。保持应用 ROOT 关闭，打开 Zygisk 后重启。检查 `boot.log` 有 `Zygisk: unavailable`，桌面和应用能启动，应用 ROOT 仍关闭
- [ ] **10.11** 分别验证关闭 Zygisk、关闭模块、开启安全模式三种情况。重启后 `boot.log` 不应出现 Zygisk 加载请求或就绪提示

## 11. 结果

| 部分 | 通过 / 失败 | 备注（报错、errno、日志文件名） |
|---|---|---|
| 2 构建 | | |
| 3 签名和安装 | | |
| 4 原有功能 | | |
| 5 启用 ROOT | | |
| 6 授权流程 | | |
| 7 真实应用 | | |
| 8 关闭后恢复 | | |
| 9 ROOT 管理应用 | | |
| 10 模块 | | |

第 2 到 6 部分和 8 全部通过，才能说这个功能在这台手机上可用。

## 已知限制（不算测试失败）

- 应用不用 `su` 也能读到 root 的私有文件：svbox 打开文件时不检查权限，拒绝授权挡不住这种读取
- 模块只支持一部分（见 [MODULES.md](MODULES.md)），Zygisk 开关仅保存偏好，无法加载 Zygisk 模块或激活 LSPosed。未提供 KernelSU
- 已获得 ROOT 的应用可以冒用“ROOT 管理”的身份修改已保存的授权（它本来就是 root），但不能批准新的请求，也不能安装模块
- 只影响 SVBox 里的 Android，不会 ROOT 鸿蒙系统
