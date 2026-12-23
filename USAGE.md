# WCN7850 Windows 802.11 Monitor 使用教程

本教程面向日常在 Windows 11 上使用 `wcnmon`（Qualcomm WCN7850 / FastConnect 7800）进行 **802.11 Monitor 空口抓包、跨频段跳频、Wireshark 实时看包以及 802.11 帧注入**。

---

## 一、使用前提（一次性确认）

1. **管理员权限**：所有切驱动、抓包与恢复脚本都需要在**以管理员身份运行的 PowerShell** 中执行。
2. **测试签名模式**：
   - 主板 BIOS 中 **Secure Boot 保持关闭**；
   - Windows 测试模式已开启（`bcdedit /enum` 中可见 `testsigning Yes`）。
   - 如果之前收工时关闭了测试模式，重新开启命令（需重启一次生效）：
     ```powershell
     bcdedit /set {current} testsigning on
     ```
   - 长期不用时如需关闭测试模式（需重启一次生效）：
     ```powershell
     bcdedit /set {current} testsigning off
     ```
3. **联网提醒**：抓包期间板载 WCN7850 会临时从原厂 `qcwlan` 切换为 `wcnmon` 代理驱动，此时板载 Wi-Fi 会短暂断开；抓包结束（或按 `Ctrl+C`）后脚本会自动免重启切回 `qcwlan`。

---

## 二、最简单方式：一键抓包脚本（推荐）

`capture_monitor.ps1` 会自动完成：**切换至 `wcnmon` → 启动抓包 → 无论正常结束还是按 `Ctrl+C` 均自动恢复原厂 `qcwlan` Wi-Fi**。

### 1. 单信道抓包（2.4 GHz / 5 GHz）
```powershell
# 2.4 GHz 信道 1（20 MHz），抓取 10 秒并保存为 PCAPNG
powershell -NoProfile -ExecutionPolicy Bypass -File .\capture_monitor.ps1 `
    -Chan 1 -Bw 20 -Duration 10 `
    -Out .\logs\ch1.pcapng

# 5 GHz 信道 36（80 MHz 宽频），抓取 15 秒
powershell -NoProfile -ExecutionPolicy Bypass -File .\capture_monitor.ps1 `
    -Chan 36 -Bw 80 -Duration 15 `
    -Out .\logs\ch36_80mhz.pcapng
```

### 2. 6 GHz 信道抓包（指定频率 MHz）
```powershell
# 6 GHz 信道 1（5955 MHz，20 MHz）
powershell -NoProfile -ExecutionPolicy Bypass -File .\capture_monitor.ps1 `
    -Freq 5955 -Bw 20 -Duration 10 `
    -Out .\logs\ch6g_5955.pcapng
```

### 3. 多信道跨频段跳频扫描（2.4 GHz + 5 GHz 混合）
```powershell
# 在信道 1、6、11、36、44、149 之间每 500 ms 切换一次，持续 20 秒
powershell -NoProfile -ExecutionPolicy Bypass -File .\capture_monitor.ps1 `
    -Hop "1,6,11,36,44,149" -HopMs 500 -Duration 20 `
    -Out .\logs\hop_scan.pcapng
```

## 三、Wireshark 实时抓包配置（`extcap` 插件）

如果希望直接在 Wireshark 界面里选择信道、实时看到滚动的 802.11 帧：

1. 将以下 3 个文件复制到 Wireshark 的用户插件目录 `%APPDATA%\Wireshark\extcap\`（如果目录不存在请手动创建）：
   - `.\user\wcn_extcap.py`
   - `.\user\wcn_extcap.bat`
   - `.\user\m3_monitor.exe`（或设置环境变量 `WCN_M3=.\user\m3_monitor.exe`）
2. 确保本机 `python` 在 `PATH` 中可用。
3. **抓包前**在管理员 PowerShell 中切到 `wcnmon` 代理驱动：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\reactivate.ps1
   ```
4. **以管理员身份打开 Wireshark** → 在接口列表中找到 **`Qualcomm WCN7850 Monitor`** → 点击右侧齿轮图标设置信道 / 带宽 / 可选跳频列表 → 双击开始实时抓包。
5. 点击 Wireshark 停止按钮后，等待约 2 秒让 `m3_monitor.exe` 自动安全复位芯片，再执行恢复脚本切回原厂 Wi-Fi：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\restore_wifi.ps1
   ```

---

## 四、直接调用 `m3_monitor.exe`（进阶 / 连续多次抓包）

如果已经手动运行过 `reactivate.ps1`（`wcnmon` 处于运行状态），可以直接反复调用 `user\m3_monitor.exe`，无需每次重新切驱动：

```powershell
# 持续抓包直到按 Ctrl+C（--duration 0）
& .\user\m3_monitor.exe --chan 6 --bw 20 --duration 0 --out .\logs\live.pcapng

# 流式输出原始 PCAPNG 到 stdout（日志自动分流至 stderr，适合管道二次处理）
& .\user\m3_monitor.exe --chan 1 --duration 5 --pipe - > .\logs\stream.pcapng
```

### 常用参数速查

| 参数 | 说明 | 默认值 |
|---|---|---|
| `--chan <ch>` | 信道号（2.4 GHz: `1..14`，5 GHz: `36..177`） | `1` |
| `--freq <MHz>` | 直接指定中心频点（支持 6 GHz `5955..7115`） | 按 `--chan` 换算 |
| `--bw <MHz>` | 信道带宽（2.4G: `20/40`；5G/6G: `20/40/80/160`） | `20` |
| `--hop <ch1,ch2,...>` | 逗号分隔的跳频信道列表（最多 32 个，支持跨频段） | 关闭 |
| `--hop-ms <ms>` | 跳频单信道停留时间（最小 `50` ms） | `500` |
| `--duration <sec>` | 抓包时长（秒）；`0` 表示持续抓包直到 `Ctrl+C` 或管道关闭 | `5` |
| `--max-pkts <N>` | 抓满 N 帧后提前停止（`0` 为不限制） | `0` |
| `--out <path>` | 输出 PCAPNG 文件路径 | `logs\m3_capture.pcapng` |
| `--pipe <name \| ->` | 流式输出到 Windows Named Pipe 或 `stdout`（`-`） | 关闭 |
| `--print-limit <N>` | 控制台实时打印前 N 帧解码摘要 | `20` |
| `--tx-mode <wmi \| tcl>` | 发包通路（无关联注入用 `wmi`） | `wmi` |
| `--tx-probe <ssid>` | 构造并发送 802.11 Probe Request | 关闭 |
| `--tx-beacon <ssid>` | 构造并发送 802.11 Beacon | 关闭 |
| `--tx-raw <hex>` | 发送自定义十六进制原始 802.11 帧 | 关闭 |
| `--tx-count <N>` | 发包次数（启用 TX 时默认 `5`） | `0` |
| `--tx-interval <ms>` | 发包间隔（毫秒） | `100` |
| `--verbose` / `-v` | 输出完整 QMI/WMI/HTT/TX 调试日志 | 关闭 |

用完后记得执行 `restore_wifi.ps1` 恢复原厂 Wi-Fi。

---

## 五、二次开发与重新编译

所有协议栈均在用户态 `.\user\` 下，修改 C 代码后**无需改动内核驱动、无需重签、无需重启**，直接编译即可生效：

```bat
cmd /c .\user\build_user.cmd
```

编译产物位于 `.\user\`：
- `m2a_boot.exe`（MHI + AMSS 固件加载验证）
- `m2b_qmi.exe`（QRTR + QMI + BDF/M3 验证）
- `m2c_wmi.exe`（CE + HTC + WMI_READY / 出厂 MAC / DBS / HTT 验证）
- `m3_monitor.exe`（Monitor 抓包 + 跳频 + 流式管道 + TX 注入主程序）

---

## 六、常见问题与应急恢复

1. **抓包异常中断后原厂 Wi-Fi 没恢复**：
   手动以管理员身份运行：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\restore_wifi.ps1
   ```
2. **查看当前网卡绑定的是 `qcwlan` 还是 `wcnmon`**：
   ```powershell
   Get-PnpDevice -InstanceId 'PCI\VEN_17CB&DEV_1107&SUBSYS_XXXXXXXX&REV_01\...' | Format-List Status,Problem,Service
   ```
   正常原厂 Wi-Fi 状态应为：`Status : OK`、`Problem : CM_PROB_NONE`、`Service : qcwlan`。
3. **打开 `\\.\WcnMon` 失败**：
   确认当前在**管理员 PowerShell** 中，且已先运行 `reactivate.ps1`（`Service : wcnmon`, `Status : OK`）。


---

## 八、面向自动化脚本与 AI Agent 的稳定调用规范（v2.0.0.5+）

从 `wcnmon.sys v2.0.0.5` 起，内核与用户态已针对**自动化/外部 Agent 调用**做了全链路防呆加固：

### 1. 驱动层安全保证
- **单实例独占**：同一时间只允许 1 个进程打开 `\\.\WcnMon`；并发打开会被内核直接拒绝并返回 `ERROR_SHARING_VIOLATION`（错误码 32），防止双进程并发写寄存器撕裂硬件状态。
- **防野 DMA / 强杀不蓝屏**：即使上层进程崩溃或被强杀（`TerminateProcess`），内核 `IRP_MJ_CLEANUP` 也会自动按顺序执行：**关闭 PCI Bus Master → 20 ms 排空在途 TLP → SoC 软复位回 `PBL` → `KeFlushQueuedDpcs()` → 释放 DMA → 释放独占锁**；下次运行 `m3_monitor.exe` 时会自动重新开启 Bus Master，无需重启系统。
- **幂等脚本切换**：`reactivate.ps1` 与 `restore_wifi.ps1` 均具备幂等检测（已处于目标驱动且内核文件 SHA256 一致时约 `0.6 s` 直接跳过，不反复重启 PCIe 设备）。如需强制重装可执行 `reactivate.ps1 -Force`。

### 2. 推荐调用流程
1. **预检状态（毫秒级，不启动固件）**：
   ```powershell
   .\user\m3_monitor.exe --check
   ```
   返回单行 JSON 与规范退出码：
   - 退出码 `0`：`{"status":"ready", ...}`，可直接抓包；
   - 退出码 `3`：`{"status":"driver_not_loaded", ...}`（需先跑 `reactivate.ps1`）或 `{"status":"busy","error":"ERROR_SHARING_VIOLATION","gle":32}`（已有实例占用，等待其退出）。
2. **结构化采集与 JSON 摘要**：
   ```powershell
   .\user\m3_monitor.exe --chan 1 --duration 5 --out logs\cap.pcapng --json-summary logs\cap.json
   ```
   - 退出码约定：`0`=成功抓包并干净复位、`1`=运行/硬件失败或 0 帧、`2`=CLI 参数错误、`3`=驱动未加载或设备被占用。
3. **优雅停止（不要直接 `proc.kill()`）**：
   - 使用 `--watch-stdin`（或 `--cmd`，会自动开启 `--watch-stdin`）通过子进程管道运行 `m3_monitor.exe` 时，父进程只需**关闭 `stdin` 管道（或发送 `QUIT\n`）**，`m3_monitor.exe` 检测到 `ERROR_BROKEN_PIPE` 后会自动执行完整安全退场流程并退出。
4. **始终恢复原厂 Wi-Fi**：
   - 自动化任务优先直接调用 `capture_monitor.ps1`（内置 `try/finally` 自动执行 `restore_wifi.ps1`）；若自行调用 `reactivate.ps1` + `m3_monitor.exe`，务必在 `finally` 中调用 `restore_wifi.ps1`。

### 3. Python 极简 SDK（`user\wcn_client.py`）
零第三方依赖，自动管理驱动切换、预检、JSON 摘要与管道优雅退场：
```python
import sys
sys.path.insert(0, r".\user")
from wcn_client import WcnClient

wcn = WcnClient()
with wcn.session():  # 自动 reactivate.ps1，退出/异常时必然执行 restore_wifi.ps1
    res = wcn.capture(chan=1, duration=5, out="logs/sdk_test.pcapng")
    print(res)       # {"ok": True, "captured_frames": ..., "dropped_frames": 0, ...}
```
- 连续多轮抓包时，在同一个 `with wcn.session():` 块内多次调用 `wcn.capture(...)`，或使用 `capture_monitor.ps1 -KeepDriver` 避免重复切驱动。
- 需要实时流式读取 PCAPNG 时，使用 `with wcn.stream(chan=1) as s:`，退出 `with` 块会自动关闭 `stdin` 触发优雅退场。
