# 中文输入桥 —— 实现说明与验收

> 配合 [`sunshine-cn-input-ARCHITECTURE.md`](sunshine-cn-input-ARCHITECTURE.md) 使用。
> 本文记录实现细节、已知坑与验收步骤。

## 1. 协议

套接字：`$XDG_RUNTIME_DIR/sunshine-input/sunshine-input.sock`；
`XDG_RUNTIME_DIR` 没设时回退到 `/tmp/sunshine-input-<uid>/sunshine-input.sock`。

帧格式：**4 字节大端长度前缀 + UTF-8 正文**。
回执：**1 字节**，`K` = 已提交，`E` = 拒绝。

扩展（`fcitx5-plugin/src/sunshineinput.cpp`）侧的校验：

- 拒绝空文本；
- 严格校验 UTF-8（拒绝非法字节序列、过长编码、代理区、越界码点）；
- 限制单条消息 1 MiB；
- 提交前确认 `InputContext::mostRecentInputContext()` 存在且 `hasFocus()`，
  否则回 `E`，**绝不把文本发给旧焦点窗口**；
- 监听套接字 backlog 64，并发连接上限 64；
- 每个连接的 fd 由 `ClientConn` 的析构函数 RAII 关闭，任何退出路径都不泄漏；
- 长度头按字节累计读取（非阻塞 fd 上不用 `MSG_WAITALL`），分片到达不丢帧；
- 1 字节回执有界重发后 `shutdown(SHUT_WR)`，主机不会白等满超时；
- 每秒一次心跳：回收 5 秒无进展或存活超过 30 秒的半开连接、核对监听 fd
  与 socket 文件 inode，必要时轻量重建（不阻塞事件循环、不抢别人的 socket）；
  提交过的帧带 `committed` 标记，异常被吞也不会重复上屏；
- fd 耗尽（EMFILE/ENFILE）时释放预留 fd 并排空积压连接，监听队列不会永久堵死；
- 扩展重启竞争：构造期只探测一次 + 尝试一次 bind，绝不 sleep 阻塞事件循环；
  只有明确判定 socket 已死才 unlink 重建（析构按 inode 认领，绝不抢活跃实例）；
  接管失败进入 passive 后由每秒心跳尝试恢复，恢复延迟 <=1s。

## 2. 主机侧实现

### 2.1 `src/platform/linux/input_method.{h,cpp}`

- `connect()` —— 串流会话开始时调用。**只观察**：探测扩展 socket 在不在，
  记下「有会话在用文本桥」。不启动/停止/重启 fcitx5，
  不写 KWin 的 VirtualKeyboard 开关，不阻塞等待桌面会话。
- `disconnect()` —— 串流会话结束时调用。**只清会话记录**，桌面会话一个字节都没动过，
  所以缺调用或重复调用都无害。
- `submit_text(utf8)` —— 把整段文本发给扩展。
  返回三态：
  - `unavailable`：扩展没装或连不上 → 调用方**保留上游行为**（走虚拟键盘）；
  - `submitted`：扩展已提交；
  - `rejected`：扩展在但拒绝了（比如没有焦点窗口）→ 调用方**不要再回退**，
    回退只会把同样会乱码的字节再注入一遍。

  发送与接收都有 1 秒超时，输入线程不会被卡住。

### 2.2 `src/platform/virtualhid_input.cpp`

`platf::unicode()` 的最前面加一段（Linux 专属，其他平台行为不变）：

```
扩展可用 → 交给扩展，直接返回
扩展不可用 → 走上游 virtualhid::unicode()
```

### 2.3 会话钩子

`src/process.cpp` 在 `proc::proc_run()` 里、`proc::terminate()` 里各调一次
`connect()` / `disconnect()`；`src/stream.cpp` 在最后一个客户端断开时调
`disconnect()`（裸 Desktop 会话走 placebo 路径，不会走到 `proc::terminate()`）。

这两个钩子现在**没有任何副作用**，只是让会话生命周期在日志里可见。

### 2.4 单元测试

`tests/unit/platform/linux/test_input_method.cpp` 用一个桩扩展服务器
（真的 `bind`/`listen`/`accept` 一个 Unix 域套接字）验证：

- 帧格式：4 字节大端长度前缀；
- 回执解析：`K` → submitted，`E`/未知字节 → rejected；
- 扩展接受时文本原样送达；
- 扩展拒绝时返回 rejected；
- 没有扩展时返回 unavailable；
- 套接字路径跟随 `XDG_RUNTIME_DIR`，没有时回退 `/tmp/sunshine-input-<uid>`；
- `connect()` / `disconnect()` 只改会话记录，不创建任何文件。

跑法：

```bash
cmake -B build -DBUILD_TESTS=ON
cmake --build build -j$(nproc)
./build/tests/test_sunshine --gtest_filter='InputMethod*'
```

Nix 侧：`nix build .#sunshine-cn-input-tests`（云端 CI 里跑）。

## 3. 桌面侧不需要改动

文本桥不依赖 KWin 的虚拟键盘开关：

```
远程文本 → Sunshine → 套接字 → fcitx5 扩展 → commitString → 当前焦点窗口
```

这条链路完全在输入法进程内部完成，KWin 的 VirtualKeyboard 开关是什么值都不影响它。
远程键盘那条**不是第二个输入法**：它进的是同一个 fcitx5 进程里的插件，
不新建输入法实例，也就不存在两个输入法抢同一条 text-input 链路的问题。

### KDE Plasma 6 上的社区标准做法

KDE Plasma 6 Wayland 要求输入法进程**由 KWin 拉起**，因此社区的标准做法是把
「虚拟键盘」设成 Fcitx 5，而不是「无」：

- ArchWiki《Fcitx5》：
  「**KDE Plasma**: Plasma on Wayland requires the input method process to be
  invoked by KWin. To achieve that, quit any running Fcitx 5 process, head to
  **System Settings > Input & Output > Keyboard > Virtual Keyboard, then select
  Fcitx 5**.」
- Fcitx 官方 wiki《Setup Fcitx 5》：
  「Simply open systemsettings, go to the "Virtual Keyboard" section, change the
  input method from "None" to **"Fcitx 5"**.」

如果把虚拟键盘设成「无」，KWin 就不再拉起 fcitx5；独立启动的 fcitx5 必须自己
拿到 `WAYLAND_DISPLAY` / `WAYLAND_SOCKET` 才能连上合成器，否则拿不到 IM 角色，
原生 Wayland 应用会没有输入上下文（浏览器打不出中文）。

所以：

- 本方案**不去碰**这一项：既不杀 fcitx5，也不改 KWin 的 VirtualKeyboard 开关；
- 桌面会话的输入法归桌面会话管，是使用方自己的选择；
- 需要调整时，由使用方在自己的桌面配置里改，不要塞进 Sunshine 或打包层。

> 历史教训：早先的实现会在会话开始时 `kill_all()` 掉所有 fcitx5 实例，
> 再把 KWin 的 VirtualKeyboard 开关 `false → true` 翻一遍。
> 这会打断用户正在用的输入法，删掉。

### 3.1 扩展存活契约

扩展常驻在 fcitx5 进程里，它一失效整条文本桥就失效，而且不会自己回来。
实现必须满足四条：

1. **资源有界**：每个客户端连接的 fd 由 `ClientConn` 析构关闭；并发连接数、
   backlog、单帧大小都有上限；半开连接 5 秒无进展或存活满 30 秒由心跳回收。
2. **故障可退**：任何一次 accept / recv / bind 失败都不能让监听队列停摆。
   fd 耗尽时用预留 fd 排空积压连接；同类错误日志按秒节流，不写爆磁盘。
3. **可自愈**：监听 fd 失效、socket 文件被误删、接管失败进入 passive，
   都由心跳周期检查并轻量重建，不需要人工重启 fcitx5。
4. **可观测**：`~/.local/state/sunshine-input/plugin.log` 每行都带 `fds=`
   （进程已打开 fd 数，每 16 行采样一次）；每秒做一次心跳检查，每 30 秒
   落一条状态快照，带连接数与累计提交/拒绝/排空计数；
   日志 8 MiB 轮转，错误日志按秒节流。

2026-11-05 的实测事故违反的是第 1 条：`dropClient()` 只从 map 里 erase，
裸 `int fd` 没有析构关闭，连续输入后攒满 fcitx5 的 1024 个 fd 名额，
`accept4()` 报 EMFILE，监听队列永久堵死，直到人工重启 fcitx5 才恢复。
修复后的验收标准：数千次连接前后，fcitx5 进程的 fd 数保持不变。

## 4. 已知坑

- **扩展没跑就静默回退。** 没装扩展（或 fcitx5 没起）时，文本仍走
  `Ctrl+Shift+U`，表现与改动前一致。要确认扩展状态，看 Sunshine 日志里的
  `input method: ...` 那几行。
- **扩展在但没有焦点窗口时文本会被拒绝。** 这是有意的：宁可不打字，
  也不把文本塞进上一个焦点窗口。
- **fcitx5 重启期间文本会丢。** 扩展退场到重启完成之间，连接会失败，
  该条文本按 `unavailable` 处理。

## 5. 验收

### 5.1 扩展装上了吗

```bash
ls -la $XDG_RUNTIME_DIR/sunshine-input/
# 目录 0700，sunshine-input.sock 0600
```

### 5.2 扩展能提交文本吗

```python
import os, socket, struct
p = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "sunshine-input/sunshine-input.sock")
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(p)
data = "中文测试".encode()
s.sendall(struct.pack(">I", len(data)) + data)
print(s.recv(1))   # b'K' 成功，b'E' 拒绝（没有焦点窗口）
s.close()
```

### 5.2.1 不抢焦点的端到端复验（已验证）

KDE Wayland 下自动化注入文本会抢焦点，影响正在使用的桌面。可以改用 fcitx5
自带的 D-Bus frontend 创建一个合成 InputContext，让扩展提交到它，再监听它自己的
`CommitString` 信号：

- 服务 `org.freedesktop.portal.Fcitx`，对象 `/inputmethod`，
  接口 `org.fcitx.Fcitx.InputMethod1`，调用 `CreateInputContext([])`；
- 返回的 IC 路径形如 `/org/freedesktop/portal/inputcontext/<n>`，
  接口 `org.fcitx.Fcitx.InputContext1`；
- 先调 `FocusIn`，再向扩展 socket 发一帧，监听 `CommitString`；
- 收到与发送内容完全一致的文本即通过；结束时 `FocusOut` + `DestroyIC`。

期望插件日志：

```
event=focus_check ... has_ic=1 has_focus=1
event=commit ... result=K
event=commit_result ... ok=1
```

2026-11-05 实测：58 字节中文整段提交，`CommitString` 内容完全一致，
插件回执 `K`，fcitx5 进程 fd 数 38 → 38。

同一轮混合压测：10,000 次空帧、2,000 次半开/残帧、1,001 次真实中文提交。
插件侧统计 `accept` 与 `drop` 均为 14,175（并发流量计入），最终 `clients=0`；
fcitx5 fd 数从 39 出发、压测中回到 39，`accept_error=0`、`fd_exhaustion=0`，
1,001 次提交全部回 `K`。

### 5.3 端到端

1. 手机 Moonlight 连上主机；
2. 手机端调出键盘，输入中文；
3. 主机上的文本框里应当一次出现整段中文，没有乱码、没有丢字；
4. Sunshine 日志里应能看到 `input method: text committed by the fcitx5 extension`。

### 5.4 没有扩展时的行为

把扩展卸掉（或停掉 fcitx5），重复 5.3：文本退回上游的 `Ctrl+Shift+U` 路径，
表现与改动前一致 —— 即老问题，不应有新的崩溃或卡顿。
