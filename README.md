# RemoteDesk 2.0 — P2P 直连远程协助（C 语言）

支持 Windows 7 / 8 / 8.1 / 10 / 11（32/64 位）和 macOS 10.13 及以上（Intel 和 Apple 芯片）。
两端可以互相控制：Win↔Mac、Win↔Win、Mac↔Mac。

## 为什么更安全

| | 旧版（中继） | 本版（P2P） |
|---|---|---|
| 画面、键鼠、剪贴板 | 经过服务器转发 | **两台电脑直接传输，不经过服务器** |
| 服务器能看到什么 | 所有流量（虽加密） | 只有设备码和 IP 地址 |
| 服务器被入侵 | 可被截流 | 拿不到任何画面和操作 |
| 不要服务器行不行 | 不行 | **可以：IP 直连模式完全不需要服务器** |

加密设计：

- 密码验证使用 **CPace PAKE**（X25519）。密码不在网络上传输，也不能用抓到的包离线暴力破解。
  - 中间人也拿不到会话密钥。
  - 握手同时完成双向确认。
- 每个包都用 **XChaCha20-Poly1305** 加密并认证。每次连接用新密钥，有防重放计数器。
- 加密库为 Monocypher 4.0.2，是经过审计的公开库。
- 被控端的防爆破规则：
  - 5 分钟内失败 5 次就锁定 60 秒。
  - 握手没完成也算一次失败。
  - 临时密码可以随时刷新。

## 目录结构

```
src/            核心（纯 C）：engine.c 连接/握手/会话，crypto.c 加密，media.c 画面编码，util.c 网络与线程
src/ui_win.c    Windows 界面（Win32 API）    src/plat_win.c  Windows 截屏 / 键鼠注入（GDI + SendInput）
mac/main.m      macOS 界面（Cocoa，Objective-C，系统界面只能这样调）   src/plat_mac.c  macOS 截屏 / 注入（CoreGraphics，C）
server/         配对服务器 rendezvous.c（只交换地址）+ systemd 服务文件
installer/      Windows 安装程序脚本（NSIS）
tests/          Linux 端到端测试（假平台层 + 真实 UDP / 加密 / KCP）
third_party/    monocypher（加密）、KCP（可靠传输）、stb_image（JPEG）
```

## 连接原理

1. 双方启动后向配对服务器登记（UDP 21116）：设备码、公网地址和局域网地址。
2. 控制端输入设备码，服务器把双方的地址互相告诉对方。
3. 双方同时向对方的局域网地址和公网地址发 UDP 包，也就是 **UDP 打洞**。打通后直接通信。
4. 在直连通道上完成 PAKE 握手，再建立 KCP 可靠传输。之后的数据都不再经过服务器。

**IP 直连**：控制端直接输入 `IP` 或 `IP:端口`（默认 UDP 21118），不需要任何服务器。

- 局域网内直接可用。
- 跨公网时，被控端路由器需要把 UDP 21118 映射到被控电脑，或者被控电脑本身有公网 IP。

## 部署配对服务器（可选，只用设备码连接时需要）

任意一台有公网 IP 的 Linux 云服务器即可。配置要求极低，1 核 512M 足够。

```bash
./build_server.sh          # 或直接用安装包里的 rd-server-linux-x64（静态编译，任何 x64 Linux 都能跑）
sudo cp dist/rd-server-linux-x64 /usr/local/bin/rd-server
sudo cp server/rd-server.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now rd-server
```

在云服务器的安全组 / 防火墙中放行 **UDP 21116**。然后在两端的“设置”中填写 `服务器IP:21116`。

服务器的行为：

- 不保存任何数据，日志里只有登记和连接请求。
- 设备码和本机绑定，用令牌防止被别人抢占。
- 每个 IP 每分钟最多发起 30 次连接请求。

## 构建

### Windows（在 Linux / WSL / macOS 上交叉编译）

```bash
sudo apt install mingw-w64 nsis
./build_win.sh
```

产物：

- `dist/RemoteDesk-Setup-2.0.0.exe`：安装版。安装时会自动添加防火墙规则。
- `dist/RemoteDesk-2.0.0-win-portable.exe`：单文件免安装版。

说明：

- 编译为 32 位静态程序，只依赖系统 DLL，Win7 32/64 位都能直接运行。
- 首次运行时，Windows 防火墙可能弹窗，请点“允许访问”。

### macOS（必须在 Mac 上构建）

```bash
xcode-select --install     # 如未安装命令行工具
./build_mac.sh
```

产物是 `dist/RemoteDesk-2.0.0-mac.dmg`，这是 Intel 和 Apple 芯片通用的二进制。

**没有 Mac 编译环境的话**，可以把源码推到 GitHub 仓库，`.github/workflows/build.yml` 会在 GitHub 的 Mac 机器上自动构建。

- 产物在 Actions 页面下载。
- 同一个流程也会构建 Windows 安装包和服务器，并运行测试。

Mac 安装和首次运行：

- **首次打开**：程序没有做苹果公证（需要每年 99 美元的开发者账号）。请在“应用程序”里右键 RemoteDesk →“打开”→“打开”。
  - macOS 15 及以上：先双击一次，再到“系统设置 → 隐私与安全性”点“仍要打开”。
- **作为被控端还需要授权**：系统设置 → 隐私与安全性。
  - **屏幕录制**：打开 RemoteDesk，否则对方看到的是黑屏或只有壁纸。
  - **辅助功能**：打开 RemoteDesk，否则对方无法操作。
  - 授权后需要退出并重新打开程序。

### 运行测试（Linux）

```bash
./tests/run_tests.sh
```

这个脚本在本机启动三个进程：配对服务器、被控端、控制端，走真实的 UDP、加密和 KCP，测试以下内容：

- 设备码 P2P 连接
- IP 直连
- 错误密码被拒绝
- 20% 丢包
- 键鼠注入
- 多显示器坐标

## 使用技巧

- 远程窗口工具栏的功能：
  - **画质**：流畅、标准、高清。
  - **显示器切换**。
  - **Ctrl⇄Cmd 互换**：Win 控制 Mac 时默认开启。按 Ctrl+C 就是 Mac 上的 Command+C。
  - **断开**。
- 剪贴板文字双向自动同步。
- 在远程窗口内，Win 键、Alt+Tab 会发给对方，不作用于本机。
- 配置文件位置：
  - Windows：`%APPDATA%\RemoteDesk\config.txt`
  - Mac：`~/Library/Application Support/RemoteDesk/config.txt`
- 可以在“设置”中设置固定密码，用于无人值守访问自己的电脑。请用足够长的密码。

## 已知限制

- **双方都是对称型 NAT 时无法打洞**。比如部分 4G/5G 网络、部分企业网络。
  - 本版**有意不提供**中继转发，因为中继正是你担心的安全风险。
  - 这种情况可以改用 IP 直连：做端口映射，或者让一方连上有公网 IP 的网络。
- Windows 的 UAC 提权窗口和登录界面属于安全桌面，普通程序无法截取或操作。
  - 要支持这类界面，需要做成系统服务。本版未实现。
- macOS 的锁屏界面同样无法控制。
- 仅支持 IPv4。
- 不支持文件传输和声音。
