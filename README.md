# WCN7850 Monitor for Windows 11

Experimental 802.11 monitor-mode driver for Qualcomm WCN7850 / FastConnect 7800 on Windows 11 x64. This is an independent research project. Use it only on equipment and networks you are authorized to monitor.

[中文说明](#中文说明) · [Usage / 使用手册](USAGE.md) · [BSD-3-Clause](LICENSE)

## Architecture

| Component | Role |
| --- | --- |
| src/ | A2 minimal WDM kernel proxy for PCIe, MMIO, DMA and interrupts |
| user/ | User-mode MHI, QMI, CE, HTC, WMI and HTT stack and PCAPNG writer |
| user/wcn_extcap.py | Wireshark extcap adapter |
| user/wcn_client.py | Python SDK for preflight, capture, streaming and driver restoration |

The INF matches `PCI\VEN_17CB&DEV_1107`. A matching ID alone does not establish board compatibility. Check the hardware revision and keep a local copy of the OEM Wi-Fi driver before testing.

## Build from source

Use Windows 11 x64, Visual Studio 2022 Build Tools with MSVC x64, Windows SDK and WDK 10.0.26100.0. Install the WDK integration so MSBuild recognizes `WindowsKernelModeDriver10.0`. This tree does not bundle a local MSBuild toolset. The batch files assume the default Build Tools installation path. Python 3.10+ is recommended for the SDK and Wireshark adapter.

Run each command from the repository root in PowerShell. Stop on any failure.

```powershell
.\build.cmd
.\user\build_user.cmd
python -m py_compile user\wcn_extcap.py user\wcn_client.py
```

Expected outputs include `x64\Release\wcnmon.sys` and `user\m3_monitor.exe`. For a local test package, review and run `.\sign.ps1` followed by `.\package.ps1`. Keep certificates and private keys local.

## Firmware

Open [linux-firmware · ath12k/WCN7850/hw2.0](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/main/ath12k/WCN7850/hw2.0) and download the raw files from one revision. A [tagged directory](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/20250410/ath12k/WCN7850/hw2.0) also lists all three. Create `firmware/` at the repository root and place these files directly inside it.

- `firmware/amss.bin`
- `firmware/board-2.bin`
- `firmware/m3.bin`

Check that the downloads are binary files, not HTML pages. Firmware is excluded from this repository and remains subject to its own license.

## Test signing and recovery

Use a dedicated test machine with local access and a second network connection. The kernel proxy exposes privileged hardware operations. Review scripts before running them. Windows [Test Signing](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option) changes boot policy and requires a restart. Secure Boot may prevent the change. Follow local security policy and restore normal signing enforcement after testing.

Switching to wcnmon disconnects Wi-Fi. The capture wrapper attempts a hot switch back to qcwlan on exit. After manual use, close capture processes and run `.\restore_wifi.ps1` in elevated PowerShell. Check that the adapter reports OK and reconnects. Recovery may require the OEM installer or a reboot. Avoid remote-only sessions and systems with multiple matching adapters.

## 中文说明

本项目面向 Windows 11 x64 上的高通 WCN7850 / FastConnect 7800。A2 极简 WDM 内核代理负责硬件访问，用户态实现 MHI、QMI、CE、HTC、WMI 和 HTT 协议栈。数据可写入 PCAPNG，也可通过 Wireshark extcap 或 Python SDK 读取。仅在授权范围内使用，抓包文件可能包含他人设备标识和通信内容。

1. 安装 VS 2022 Build Tools 的 x64 C++ 工具、10.0.26100.0 版 SDK 和 WDK，确认 MSBuild 可识别内核驱动工具集。脚本按 Build Tools 默认安装路径编写，仓库不附带本机工具集。
2. 在仓库根目录按上方 Build from source 的顺序运行命令。需要本地测试包时，先检查并运行 `.\sign.ps1`，再运行 `.\package.ps1`。不要分享私钥。
3. 确认板卡版本。由上方 Firmware 链接进入官方 linux-firmware，在同一版本下分别下载三个原始二进制文件，按清单放入根目录下的 `firmware/`。固件遵循上游许可。
4. 使用有本地控制台和备用网络的测试机，提前保存原厂驱动。测试签名会改变系统启动策略，重启后生效，可能受安全启动限制。测试结束后恢复正常签名策略。
5. 切换到监测驱动会中断 Wi-Fi。封装脚本退出时会尝试热切回原厂驱动。手动操作时先停止抓包，再以管理员身份执行 `.\restore_wifi.ps1`，确认 qcwlan 状态正常且可联网。恢复失败时可能需要重装原厂驱动或重启。多张同型号网卡可能导致脚本选错设备。

## Credits and licensing / 致谢与许可

Thanks to [Linux ath12k](https://github.com/torvalds/linux/tree/master/drivers/net/wireless/ath/ath12k) and [OpenBSD qwz](https://github.com/openbsd/src/blob/master/sys/dev/pci/if_qwz_pci.c) for reference implementations and hardware definitions. Original project code is released under [BSD-3-Clause](LICENSE). Upstream works retain their respective notices and terms.

感谢 Linux ath12k 和 OpenBSD qwz 提供硬件定义与实现参考。项目原创代码采用 BSD-3-Clause，上游代码及固件保留各自的许可要求。

## Development note / 开发说明

This project was developed with AI-assisted coding and iteratively tested and verified on real Qualcomm WCN7850 hardware under Windows 11 x64.

本项目在 AI 辅助编码下完成，并在 Windows 11 x64 真实高通 WCN7850 硬件上经过反复实机测试与验证。
