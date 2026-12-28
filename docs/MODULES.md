# 模块（兼容子集）

SVBox 能安装一部分 Magisk 格式的模块 zip。这里没有 Magisk，也没有独立内核，所以不保证现成模块都能用。代码在 `modules/module_store.cpp`，测试是 `tests/test_modules.py`。

## 支持什么

| 内容 | 处理 |
|---|---|
| `system/`、`system/vendor/` 文件 | 开机时叠加；`.replace` 隐藏镜像里的整个目录 |
| `system.prop` | 开机前写入；SVBox 自己设置的属性（ADB、GPU、机型等）不能改 |
| `post-fs-data.sh` | zygote 启动前运行，最多 10 秒 |
| `service.sh` | zygote 启动几秒后运行，最多 5 分钟 |
| `boot-completed.sh` | 桌面服务就绪后运行，最多 1 分钟 |
| `customize.sh` | 你确认后，在设备运行时执行一次，最多 5 分钟（见下） |
| `zygisk/`、`sepolicy.rule` | **不支持** |
| `system/product/`、`system/system_ext/` | **不生效**：这两个分区直接从镜像挂载 |
| 程序和 `.so` | 会叠加，但手机限制未签名代码，可能无法运行 |

含后四类内容，或安装脚本还没成功运行的模块默认停用，界面会写明原因。没有提供 `magisk` 命令。

## 安装脚本 `customize.sh`

- 以容器内 root 运行，能读写这台 Android 设备里的所有数据。界面会先说明并要求确认；设备没启动时只安装文件，之后可在列表里点“运行脚本”。
- 只有这个进程能看到临时目录 `/svbox_install`。成功后宿主把 `$MODPATH` 的内容收回；失败、超时或设备停止时模块保持原样，可以重试。
- 收回时拒绝链接、特殊文件、不安全的文件名和超出大小限制的结果。
- 提供：`MODPATH`、`TMPDIR`、`ZIPFILE`、`ARCH`、`API`、`BOOTMODE`、`REPLACE`、`SKIPUNZIP=1`、`ui_print`、`abort`、`set_perm`、`set_perm_recursive`、`mktouch`、`grep_prop`。
- `MAGISK_VER` 是 `SVBox`，`MAGISK_VER_CODE` 是 `20400`，只表示支持的模块格式（Zygisk 之前的版本），不代表装了 Magisk。
- 不支持音量键选择；脚本自带的程序在手机上可能无法运行。
- 脚本对 `/data` 的改动不会随模块移除而还原。

## Zygisk 兼容层开关

在设备设置里打开“启用模块”后，可以保存这台设备的 Zygisk 偏好。默认关闭，和应用 ROOT 授权相互独立。关闭模块或进入安全模式会保留偏好，但启动时忽略它。

当前版本尚未接入访客加载器。开启后重启，若模块开关和安全模式允许，`boot.log` 会记录 `Zygisk: unavailable`，Android 仍按原方式启动。模块包中的 `zygisk/` 不会加载，LSPosed 也不会激活。

## 规则

- 默认关闭，在设备设置里打开。所有改动重启设备后生效。
- 只能在 SVBox 里安装和开关；Android 里的“ROOT 管理”只能查看。
- 模块按 id 排序应用，后面的覆盖前面的，但不会覆盖 SVBox 自己注入的文件（如 `su`、GPU 库、`build.prop`）。
- 脚本目录是 `/svbox_modules/<id>`（环境变量 `MODDIR`），不是 `/data/adb/modules/<id>`。脚本在里面写的文件重启后丢失。
- 模块原件和状态存在 `<设备数据目录>/modules/`，不挂载进 Android。停用或移除后重启即还原；脚本自己写进 `/data` 的内容除外。
- 安装时拒绝：越界路径、链接、重复文件、`.wh.` 开头的文件、加密包、超过 4000 个文件或解压后超过 512 MB 的包。
- 连续两次开机没有完成会自动进入安全模式，停用全部模块。开机途中手动停止也算一次。
