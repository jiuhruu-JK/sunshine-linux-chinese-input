# 交接说明

> 记录本仓库当前状态、边界与后续动作。与
> [`docs/sunshine-cn-input-ARCHITECTURE.md`](docs/sunshine-cn-input-ARCHITECTURE.md) 配套阅读。

## 1. 仓库是什么

`jiuhruu-JK/sunshine-linux-chinese-input` 是 LizardByte/Sunshine 的 fork，
唯一的**功能**改动是 Linux 串流时的中文输入：远程文本不再走
`Ctrl+Shift+U` 合成（会被应用当成快捷键，表现为乱码丢字），
而是整段交给 fcitx5 扩展，由输入法用 `InputContext::commitString()` 上屏。

除文本输入外，抓屏、编码、权限、音频、网络、WebUI、配置项默认值等
一律沿用上游。

## 2. 当前状态

| 项 | 状态 |
|---|---|
| 基线 | 上游 `v2026.1222.2918`（commit `93cf1bca8`），祖先关系已接上（CI 里用 `-s ours` 接的）；2026-12-22 本机完成同步并推送 origin |
| 上游同步 | `.github/workflows/sync-upstream.yml` 每日合并上游最新 tag；子模块自动重新收录 |
| 边界门禁 | `ci/check-boundary.sh`，白名单之外有差异就失败 |
| 云端编译 | `.github/workflows/nix-build.yml` → nix build + 单元测试 + 推 Cachix；2026-10-22 已跑通（17 个用例通过，产物可从 Cachix 拉到） |
| 本机编译 | 2026-12-22 在 jkpc（Ubuntu 26.04）本地源码构建并安装到 `/usr/local`（见第 5 节第 1 条） |
| Nix 包 | `sunshine-cn-input`、`fcitx5-sunshine-input`、`sunshine-cn-input-tests` |
| 收录的第三方 | 按上游指定提交原样收录，清单见 `ci/vendored-submodules.txt` |

上游同步的分工：本机克隆上游是浅克隆，再往前的历史拉不下来，
带着上游祖先的提交推不上远端。所以仓库里只记基线（`upstream-baseline`），
祖先关系由云端 CI 用 `-s ours` 接上，再合并上游最新 tag。

## 3. 相对上游允许的差异

```
src/platform/linux/input_method.h
src/platform/linux/input_method.cpp
src/platform/virtualhid_input.cpp
src/process.cpp
src/stream.cpp
cmake/compile_definitions/linux.cmake
tests/unit/platform/linux/test_input_method.cpp
```

仓库自有内容（不与上游比对）：`README.md`、`flake.nix`、`flake.lock`、
`upstream-version`、`nix/`、`ci/`、`.github/`、`fcitx5-plugin/`、
`docs/UPSTREAM-README.md`、`docs/sunshine-cn-input-*.md`。

## 4. 已经踩过的坑（别再踩）

- **实现不许藏在收录的第三方依赖里。** 早先的文本桥被就地打进了
  `third-party/libvirtualhid` 的 `uhid_backend.cpp`：边界门禁看不见它，
  上游升级该子模块时它还会被覆盖。现在实现统一在
  `src/platform/linux/input_method.*`，门禁还会显式检查收录目录里
  有没有本仓库的实现。
- **不许接管用户的输入法进程。** 早先的实现会 `kill_all()` 掉所有 fcitx5 实例，
  再把 KWin 的 VirtualKeyboard 开关 `false → true` 翻一遍。
  这与社区结论相反（KDE 虚拟键盘应设为「无」，fcitx5 走 `text-input-v3`），
  会打断用户正在用的输入法。现在 `connect()` / `disconnect()` 只做观察。
- **不许用打包层改行为。** 打包层只做 Nix 沙箱必需的脚手架修补
  （npm、boost、systemd/udev 路径、Qt wrapper、FHS 路径）。
- **`callPackage` 会用 `pkgs` 里的同名属性覆盖函数默认值。**
  `src` 必须显式传，否则会拿到 `pkgs.src`（现在是个会抛异常的占位）。
- **`lib.getExe'` 要传 derivation，不是包名。**
- **`cmakeFeature` 只接受字符串**，布尔选项用 `lib.cmakeBool`。
- **`cachix-action` 必须放在构建步骤之前。** 它靠守护进程的 post-build hook
  捕获路径；放在构建之后，守护进程启动时增量已经是空的，构建看起来成功，
  但缓存里什么都没有。验证方法：`curl https://sunshine-cn-input.cachix.org/<hash>.narinfo`
  返回 200。
- **测试变体的 `$out` 不能是空的。** 收尾阶段 `autoPatchelfHook` 发现没有任何
  输出路径会直接失败；测试结果文件写进 `$out/share/sunshine-cn-input/` 即可。

## 5. 待办

1. **本机源码构建（2026-12-22 已在 jkpc 跑通）。** 云端 CI 与本机构建并存；本机重建步骤：
   ```bash
   git clone https://github.com/jiuhruu-JK/sunshine-linux-chinese-input.git
   cd sunshine-linux-chinese-input
   # 版本号必须走 CI 路径传参：分支叫 main 时本地逻辑会退化成 0.0.0-<sha>-dirty，
   # 更新检查器永远认为落后。BRANCH+BUILD_VERSION 双变量缺一不可。
   BRANCH=main BUILD_VERSION=v2026.1222.2918 \
     cmake -B build -DCMAKE_BUILD_TYPE=Release \
       -DSUNSHINE_ENABLE_CUDA=OFF -DSUNSHINE_BUILD_TESTS=OFF
   cmake --build build -j$(nproc)
   sudo cmake --install build          # pkexec 弹窗，别用 sudo
   cmake -B build-plugin -S fcitx5-plugin && cmake --build build-plugin
   sudo cp build-plugin/libsunshineinput.so /usr/lib/x86_64-linux-gnu/fcitx5/
   sudo cp fcitx5-plugin/sunshineinput.conf /usr/share/fcitx5/addon/
   ```
   Ubuntu 26.04 依赖（apt install）：libpulse-dev libxkbcommon-dev libcurl4-openssl-dev
   libboost-all-dev qt6-base-dev libfcitx5core-dev libfcitx5utils-dev
   extra-cmake-modules libwayland-dev libgles2-mesa-dev libegl1-mesa-dev
   libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev
   libva-dev libdrm-dev libnuma-dev libcap-dev libsystemd-dev libudev-dev
   pkg-config libminiupnpc-dev glslc libpipewire-0.3-dev python3-jinja2
   libgbm-dev libxcb1-dev libxcb-shm0-dev libxcb-xfixes0-dev libxcb-randr0-dev
   libxcb-cursor-dev libx11-dev libxext-dev libxfixes-dev libxrandr-dev
   libxi-dev libxss-dev libicu-dev。pkg-config 查不到 fcitx5-core（.pc 名是
   Fcitx5Core）与 boost（无 .pc）属正常，find_package 不受影响。
   **装完插件后不要自己 pkill/nohup 重启 fcitx5**——KDE Wayland 下 fcitx5 必须
   由 KWin 经 `fcitx5-wayland-launcher` 拉起才有协议（protocol: 1）；手动实例
   protocol: 0，Wayland 原生应用输入全断。正确重载方式见
   `~/.config/FCITX5-WAYLAND-交接.md`（注销重登，或 KWin 虚拟键盘 toggle）。
2. **桌面侧不用配合任何设置。** 文本桥与 KWin 的虚拟键盘开关无关；
   本方案也不去动 fcitx5 进程与 KWin 的 VirtualKeyboard 开关。
   KDE Plasma 6 Wayland 上，社区标准做法是「虚拟键盘 = Fcitx 5」（由 KWin 拉起
   fcitx5，ArchWiki《Fcitx5》与 Fcitx 官方 wiki《Setup Fcitx 5》都这么写），
   本机走的正是这条。设成「无」的话 KWin 就不拉 fcitx5，独立跑的 fcitx5
   拿不到 Wayland socket，就没有 IM 角色，浏览器会打不出中文。
3. **托盘的 Restart 有坑**：上游 `drop_elevated_privileges` 会把 CAP_PERMITTED
   一并清掉，重初始化之后抓屏权限永久丢失。需要重启时用
   `systemctl --user restart sunshine`。
4. **同步上游后如果白名单文件冲突**，流水线会失败，等人工合并；
   子模块升级由 `ci/vendor-submodules.sh` 自动重新收录。
5. **手机语音输入会发「整段累积文本」而不是增量**（Moonlight 客户端语音
   输入的固有行为）。插件 2026-12-22 已加同焦点增量去重：新文本以上次
   提交内容为前缀时只提交新增后缀，整段与上次完全相同则不提交；换焦点
   （uuid 变）一律整段提交，避免跨应用串扰。若再遇重复上屏，先查
   `lastCommitIcUuid_` 逻辑有没有被上游合并冲掉。
6. **插件 .so 不受包管理器管辖**：`libsunshineinput.so` 与系统 fcitx5
   ABI 强耦合（依赖 `libFcitx5Core.so.7`），apt 升级 fcitx5 时它不会
   自动重建。soname 若 bump，插件会静默加载失败（OnDemand=False 意味着
   每次启动都白试一次，但不拖垮 fcitx5）。升级 fcitx5 后要手动重编插件：
   依赖头文件变化通常直接编译报错，按报错补 apt 包即可。
