# ESP32-S3 无线打印服务器（免驱 AirPrint / IPP + 多协议兼容）

基于 **ESP-IDF v5.5.6** 的纯单板 ESP32-S3 USB Host 无线打印服务器。无需树莓派、NAS 或常开电脑，直接把有线 USB 打印机（已实测 **富士施乐 DocuPrint P225 db**，`CMD: PJL,HBP`）变成支持 **iOS AirPrint / Android Mopria / macOS / Linux / Windows** 的无线打印机。

## 功能特点

- **原生免驱打印（AirPrint / IPP）**：内置轻量级 HTTP/1.1 + IPP 1.1/2.0 服务（端口 `631`，路径 `/ipp/print`），支持 `Transfer-Encoding: chunked` 与 `Expect: 100-continue`。
- **PSRAM 多页任务队列缓存**：利用板载 8MB Octal PSRAM 以 32KB 分块链表缓存打印任务（总上限 `6MB`，最多 `8` 个任务）；后台任务（Core 1）异步解码出纸并逐块释放内存，手机/电脑发送完即可断开，无需等待出纸完成。
- **多协议自动识别与多后端编码**：根据 IEEE 1284 `CMD:` 与 USB 接口协议自动识别打印机能力，支持 **HBP (Mode 1030)**、**PCL 5 / PCL 3 Raster (PackBits)**、**ESC/POS 热敏光栅** 三种光栅输出后端，并支持按能力动态通告及直通 `application/pdf`、`application/postscript`、`application/vnd.hp-pcl`、`text/plain`。
- **IPP-over-USB (`0x04`) 双向通道**：已实现 USB 接口协议 `0x04` 识别与 Bulk IN 读取接口（`usb_printer_read()`），不阻塞 USB Host 事件任务（当前尚未接通完整 HTTP-over-USB 转发与真机联调）。
- **手机 / 电脑自动发现（mDNS + WS-Discovery）**：通过 mDNS 广播 `_ipp._tcp`、AirPrint 子类型 `_universal._sub._ipp._tcp`、`_pdl-datastream._tcp`（`9100`）、`_http._tcp`（`80`）；新增 UDP `3702` **WS-Discovery** 响应与 `/wsd` DPWS 元数据接口，提升 Windows 自动发现能力。
- **Raw TCP 9100 透传**：保留兼容模式，支持传统原厂驱动直接走 `9100` 端口打印，具备单任务互斥与 30 秒空闲超时自动释放。
- **USB Host 打印机热插拔**：自动枚举 USB Printer Class (`0x07`)，通过异步 `GET_DEVICE_ID` 控制传输解析 IEEE 1284 厂商、型号和指令集（`CMD`）。
- **零接触配网**：首次上电或重连失败时自动开启热点 `ESP32-PrintServer-XXXX` 并启用 Captive Portal 弹窗配网；支持异步非阻塞 Wi-Fi 扫描、去重与按信号强度排序；长按 `BOOT`（`GPIO0`）3 秒可清除配置并重新配网。
- **内嵌 Web 管理页**：支持查看打印机与网络状态、当前选用的后端与协议列表（`/api/status` 暴露 `printer.backend` / `printer.protos` 及 `ipp.queued` / `ipp.qbytes`）、SRAM/PSRAM/RSSI/运行时间监控、重启、打印图形化 HBP 测试页，以及下载 `/setup.sh` 和 `/setup.ps1`。

## 已验证硬件

- **开发板**：`ESP32-S3-WROOM-1`（`N16R8`，双 USB-C 口，QFN56 rev v0.2，8MB Octal PSRAM，16MB Flash，240MHz CPU，CH343 UART 串口）
- **打印机**：`FX DocuPrint P225 db`（USB ID `0550:0189`，`CMD: PJL,HBP`）

<p align="center">
  <img src="docs/images/esp32s3-wroom-1.png" alt="ESP32-S3-WROOM-1 双 USB-C 开发板实物参考图" width="320" />
</p>
<p align="center"><sub>ESP32-S3-WROOM-1（N16R8，双 USB-C 口）开发板实物参考图</sub></p>

## 协议支持与真机实测状态

> **说明**：目前手上仅有 **富士施乐 DocuPrint P225 db (`CMD: PJL,HBP`, `proto=2`)** 一台打印机，因此下列除已标注“已真机实测”外的协议，均因**缺乏对应实体设备**尚未进行真机出纸/联调验证，欢迎拥有对应设备的开发者测试并提交 Issue/PR 反馈。

| 协议 / 功能 | 实现状态 | 真机实测状态 | 说明 |
| :--- | :--- | :--- | :--- |
| **IPP 1.1/2.0 / AirPrint (`image/urf`, `image/pwg-raster`)** | 已实现 | ✅ 已真机实测 | 已在 `FX DocuPrint P225 db` + macOS/手机验证发现、属性协商与光栅解码 |
| **Brother / Fuji Xerox PJL + HBP (Mode 1030)** | 已实现 | ✅ 已真机实测 | 已在 `FX DocuPrint P225 db` 真机打印验证 |
| **mDNS / AirPrint 广播** | 已实现 | ✅ 已真机实测 | `_ipp._tcp`、`_universal._sub._ipp._tcp`、`_pdl-datastream._tcp`、`_http._tcp` |
| **Raw TCP `9100` 透传** | 已实现 | ✅ 已真机实测 | 支持原厂驱动直连 `9100` 端口打印 |
| **WS-Discovery (WSD, UDP `3702` + `/wsd`)** | 已实现 | ⚠️ 仅协议探针验证 | 已通过 UDP `Probe`/`ProbeMatch` 与 HTTP `/wsd` XML 验证，**暂未在真实 Windows 电脑“添加打印机”流程中实测** |
| **PCL 5 / PCL 3 Raster (`\033*b2M` PackBits + 可选 PJL)** | 已实现 | ❌ 未真机实测 | 手上无支持 PCL 的激光/喷墨打印机，未做真机出纸验证 |
| **ESC/POS 热敏光栅 (`GS v 0`, 80mm/576 点宽)** | 已实现 | ❌ 未真机实测 | 手上无 ESC/POS 热敏小票机，未做真机出纸与切纸验证 |
| **PDF / PostScript / PCLXL 直通 (`application/pdf`, `application/postscript`, `application/vnd.hp-pcl`)** | 已实现（识别与动态通告 + 直通） | ❌ 未真机实测 | 手上无支持 PDF/PS/PCLXL 直打的设备，未做真机验证 |
| **TSPL / ZPL / CPCL 标签协议识别与 RAW 直通** | 已实现（识别与 RAW 直通） | ❌ 未真机实测 | 手上无标签打印机，未做真机验证 |
| **IPP-over-USB (`0x04`)** | 部分实现（识别 + Bulk IN 通道） | ❌ 未真机实测 | 手上无 `proto=4` USB 打印机；目前仅完成协议识别与 `usb_printer_read()` 底层通道，尚未接通完整 HTTP-over-USB 转发 |
| **HP ZjStream/XQX、Canon CAPT、Samsung SPL 等私有协议** | 暂未支持 | — | 依赖闭源滤镜或大内存，建议由 Linux/CUPS 宿主机处理 |
| **IPPS (TLS over IPP)** | 暂未支持 | — | 当前仅提供明文 IPP（端口 `631`） |

## 目录结构

| 文件 | 说明 |
| :--- | :--- |
| `main/main.c` | 应用入口与任务协调（USB Host / Wi-Fi / TCP 9100 / IPP 631 / Web 80 / mDNS / WSD） |
| `main/usb_printer.c` | USB Host Printer Class (`0x07`) 枚举、热插拔、异步 `GET_DEVICE_ID`、Bulk OUT 与 Bulk IN 传输 |
| `main/printer_proto.c` | IEEE 1284 协议能力识别、PCL 5/3 PackBits 与 ESC/POS (`GS v 0`) 光栅编码器 |
| `main/hbp_encoder.c` | PJL + Mode 1030 差分压缩光栅编码器与内置 5×7 点阵图形测试页 |
| `main/raster_decoder.c` | `image/urf` / `image/pwg-raster` 流式 PackBits 解码、抖动与多后端路由（HBP / PCL5 / ESC/POS / RAW） |
| `main/print_spooler.c` | 基于 PSRAM 32KB 分块链表的异步多页打印队列（上限 `6MB` / `8` 任务） |
| `main/ipp_server.c` | IPP 1.1/2.0 服务端（异步入队、任务状态历史、`document-format-supported` 动态通告） |
| `main/tcp_print_server.c` | Raw TCP `9100` 打印数据透传服务 |
| `main/mdns_service.c` | mDNS 广播（`_ipp._tcp`、`_universal._sub._ipp._tcp`、`_pdl-datastream._tcp`、`_http._tcp`） |
| `main/wsd_service.c` | Windows WS-Discovery (UDP `3702`) 发现响应与设备 UUID 生成 |
| `main/wifi_manager.c` | STA/AP 配网管理、NVS 持久化、异步扫网与 `BOOT` 长按重置 |
| `main/dns_portal.c` | 配网热点模式下的 Captive Portal DNS 劫持 |
| `main/web_server.c` | 内嵌中文配网/状态页、`/wsd` 元数据 XML 与一键配置脚本下载接口 |

## 双 USB-C 开发板接线

1. **UART 口**：连接电脑，用于烧录固件和查看串口日志。
2. **Native USB OTG 口**：通过支持数据传输的 `USB-C` 转 `USB-B` 线连接有线打印机。
3. **5V VBUS 供电**：确保开发板 OTG 口能向外输出 `5V`（部分开发板需要短接 `OTG`/`5V` 焊盘或打开开关）。

## 构建与烧录

如果不想自己搭编译环境，可直接到 [GitHub Releases](https://github.com/Eastorie/esp32s3-wireless-print-server/releases) 下载编译好的固件（含 `0x0` 单文件合并固件 `esp32s3_print_server-v1.0.0-merged.bin` 与分立固件）。

需要 **ESP-IDF v5.5.x**（已验证 `v5.5.6`，`espressif/mdns` 依赖会通过 `main/idf_component.yml` 自动拉取）。

```bash
# 1. 加载 ESP-IDF 环境（替换 <IDF_PATH> 为本机实际路径）
source <IDF_PATH>/export.sh

# 2. 编译固件
idf.py build

# 3. 烧录并查看串口日志（替换 <PORT> 为实际串口）
idf.py -p <PORT> flash monitor
```

> **macOS + CH343 串口烧录提示**：如果使用 `esptool` 默认参数上传 stub 或写 Flash 时出现 `0107: Checksum error` / `0105`，可将分块大小降为 `0x100` 并配合 `--no-stub` 烧录：
>
> ```bash
> python - <<'PY'
> import esptool, sys
> esptool.loader.ESPLoader.FLASH_WRITE_SIZE = 0x100
> sys.argv = [
>     "esptool.py", "--chip", "esp32s3", "-p", "<PORT>", "-b", "460800",
>     "--no-stub", "--before", "default_reset", "--after", "hard_reset",
>     "write_flash", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB",
>     "0x0", "build/bootloader/bootloader.bin",
>     "0x8000", "build/partition_table/partition-table.bin",
>     "0x10000", "build/esp32s3_print_server.bin",
> ]
> esptool.main()
> PY
> ```

## 使用流程

1. **首次配网**：给 ESP32-S3 上电，手机连接热点 `ESP32-PrintServer-XXXX`（若未自动弹窗则访问 `http://192.168.4.1`），扫描并选择家庭 Wi-Fi，保存后设备自动重启连网。
2. **手机免驱打印**：在同一 Wi-Fi 下打开任意照片/网页 → 分享 → 打印 → 选择 **`ESP32-S3 AirPrint`** 直接打印。
3. **电脑免驱添加**：
   - **macOS / Linux**：系统设置添加打印机时直接选择搜到的 **`ESP32-S3 AirPrint`**，或访问设备网页下载 `/setup.sh`（内部执行 `lpadmin -v ipp://<IP>:631/ipp/print -m everywhere`）。
   - **Windows**：可通过 IPP（`http://<IP>:631/ipp/print`）添加，或使用原厂驱动配合网页下载的 `/setup.ps1` 添加 TCP `9100` 端口。
4. **重置配网**：在网页管理页点击“重置配网”，或长按开发板 `BOOT`（`GPIO0`）按键 3 秒。

## 致谢与协议参考

- PJL + Mode 1030 (`brlaser`) 压缩协议参考了开源项目 [pdewacht/brlaser](https://github.com/pdewacht/brlaser)。

## License

[MIT](LICENSE)
