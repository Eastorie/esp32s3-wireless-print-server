# ESP32-S3 无线打印服务器（免驱 AirPrint / IPP + PJL/HBP）

基于 **ESP-IDF v5.5.6** 的纯单板 ESP32-S3 USB Host 无线打印服务器。无需树莓派、NAS 或常开电脑，直接把仅支持 `USB` + `PJL,HBP` 协议的有线激光打印机（已实测 **富士施乐 DocuPrint P225 db**）变成支持 **iOS AirPrint / Android Mopria / macOS & Linux 免驱直连** 的无线打印机。

## 功能特点

- **原生免驱打印（AirPrint / IPP）**：内置轻量级 HTTP/1.1 + IPP 1.1/2.0 服务（端口 `631`，路径 `/ipp/print`），支持 `Transfer-Encoding: chunked` 与 `Expect: 100-continue`。
- **流式光栅解码 + HBP 编码**：边接收边解码 **Apple Raster (`image/urf`)** 与 **PWG Raster (`image/pwg-raster`)**，经 4×4 Bayer 有序抖动转为黑白点阵，再流式编码为 **PJL + Mode 1030（Brother / Fuji Xerox HBP，`brlaser` 兼容）** 分带发往 USB 打印机，低内存占用、无需整页缓存。
- **手机 / 电脑自动发现（mDNS）**：广播 `_ipp._tcp`、AirPrint 子类型 `_universal._sub._ipp._tcp`、`_pdl-datastream._tcp`（端口 `9100`）及 `_http._tcp`（端口 `80`）。
- **Raw TCP 9100 透传**：保留兼容模式，支持传统原厂驱动直接走 `9100` 端口打印，具备单任务互斥与 30 秒空闲超时自动释放。
- **USB Host 打印机热插拔**：自动枚举 USB Printer Class (`0x07`)，通过异步 `GET_DEVICE_ID` 控制传输解析 IEEE 1284 厂商、型号和指令集（`CMD`）。
- **零接触配网**：首次上电或重连失败时自动开启热点 `ESP32-PrintServer-XXXX` 并启用 Captive Portal 弹窗配网；支持异步非阻塞 Wi-Fi 扫描、去重与按信号强度排序；长按 `BOOT`（`GPIO0`）3 秒可清除配置并重新配网。
- **内嵌 Web 管理页**：支持查看打印机与网络状态、打印图形化 HBP 测试页（含型号/IP/IPP 地址与棋盘格），以及动态下载 macOS/Linux 免驱脚本（`/setup.sh`）和 Windows TCP 端口脚本（`/setup.ps1`）。

## 已验证硬件

- **开发板**：双 USB-C 口 `ESP32-S3`（QFN56 rev v0.2，8MB PSRAM，16MB Flash，CH343 UART 串口）
- **打印机**：`FX DocuPrint P225 db`（USB ID `0550:0189`，`CMD: PJL,HBP`）
- **预期兼容**：同样支持 **Brother / Fuji Xerox PJL + Mode 1030 (`brlaser`)** 协议的其他黑白激光打印机。

## 目录结构

| 文件 | 说明 |
| :--- | :--- |
| `main/main.c` | 应用入口与任务协调（USB Host / Wi-Fi / TCP 9100 / IPP 631 / Web 80 / mDNS） |
| `main/usb_printer.c` | USB Host Printer Class (`0x07`) 枚举、热插拔、异步 `GET_DEVICE_ID` 与 Bulk OUT 传输 |
| `main/hbp_encoder.c` | PJL + Mode 1030 差分压缩光栅编码器与内置 5×7 点阵图形测试页 |
| `main/raster_decoder.c` | `image/urf`（Apple Raster）与 `image/pwg-raster` 流式 PackBits 解码与抖动 |
| `main/ipp_server.c` | IPP 1.1/2.0 服务端（`Get-Printer-Attributes` / `Print-Job` / `Create-Job` / `Send-Document` 等） |
| `main/tcp_print_server.c` | Raw TCP `9100` 打印数据透传服务 |
| `main/mdns_service.c` | mDNS 广播（`_ipp._tcp`、`_universal._sub._ipp._tcp`、`_pdl-datastream._tcp`、`_http._tcp`） |
| `main/wifi_manager.c` | STA/AP 配网管理、NVS 持久化、异步扫网与 `BOOT` 长按重置 |
| `main/dns_portal.c` | 配网热点模式下的 Captive Portal DNS 劫持 |
| `main/web_server.c` | 内嵌中文配网/状态页与一键配置脚本下载接口 |

## 双 USB-C 开发板接线

1. **UART 口**：连接电脑，用于烧录固件和查看串口日志。
2. **Native USB OTG 口**：通过支持数据传输的 `USB-C` 转 `USB-B` 线连接有线打印机。
3. **5V VBUS 供电**：确保开发板 OTG 口能向外输出 `5V`（部分开发板需要短接 `OTG`/`5V` 焊盘或打开开关）。

## 构建与烧录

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
>     "write_flash", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "4MB",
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
