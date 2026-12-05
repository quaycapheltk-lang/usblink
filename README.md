# USBLink

Stream một màn hình của laptop (Hyprland/Omarchy, RTX 4060 NVENC) sang điện thoại Android qua **cáp USB** (adb forward, không cần mạng), kèm cảm ứng đa điểm 10 ngón ngược lại. Dùng chính: chơi Liên Quân (chạy trong Waydroid) trên màn hình điện thoại.

## Yêu cầu

- Linux + **Hyprland** bản có cấu hình Lua (thử trên 0.56, Omarchy). Cần `hyprctl output create headless` và wlr-screencopy.
- GPU **NVIDIA** có NVENC; FFmpeg (`libavcodec`, `libavutil`, `libswscale`) build có `hevc_nvenc`/`h264_nvenc`; `wayland-client`, `pkg-config`, `g++`.
- Quyền ghi `/dev/uinput` (thường là nhóm `input`).
- `adb`, Python 3. Điện thoại Android 10+ đã bật **Gỡ lỗi USB** và cho phép máy tính này.
- Để build app: Android SDK `build-tools;35.0.0` + `platforms;android-35` (đặt `ANDROID_HOME`, mặc định `~/Android/Sdk`), JDK 11+.
- Chế độ game/Android cần **Waydroid**; game ARM cần lớp dịch ARM (ví dụ libhoudini qua [waydroid_script](https://github.com/casualsnek/waydroid_script)). Game mặc định là Liên Quân, đổi `game_package` trong file cấu hình. Chế độ *Màn hình PC* không cần Waydroid.

## Cài đặt

```bash
bash android/build_apk.sh   # tạo android/usblink-client.apk (tự tạo khóa ký debug nếu chưa có)
./usblink install           # build host, cài dịch vụ systemd user, lệnh `usblink`, mục menu
```

Cắm điện thoại: dịch vụ tự cài app lên máy rồi mở menu.

## Dùng

- **Cắm điện thoại** → app USBLink tự mở, hiện menu: *Liên Quân* / *Android (Waydroid)* / *Màn hình PC*.
- **Trên điện thoại**: chạm chế độ. Đang chơi bấm *Quay lại* = về menu. Rời app rồi quay lại = vào lại chế độ cũ.
- **Trên máy tính**: `usblink start game|android|desktop`, `usblink stop` (`--all` tắt luôn Waydroid), `usblink status`, `usblink logs`. Menu ứng dụng có 4 mục "USBLink: …".
- Rút cáp giữa chừng rồi cắm lại trong 10 phút → tự vào lại chế độ cũ.
- Cấu hình: `~/.config/usblink/usblink.conf` (sửa xong: `systemctl --user restart usblinkd`).

## Thành phần

| File | Vai trò |
|---|---|
| `usblinkd.py` | Dịch vụ nền (systemd user `usblinkd.service`). Theo dõi adb, cài/cập nhật app, mở app, bắt tay, chuẩn bị màn ảo + Waydroid, chạy `usblink-host`, tự phục hồi. Socket điều khiển `$XDG_RUNTIME_DIR/usblink.sock` (JSON 1 dòng). |
| `usblink` | CLI + `install`/`uninstall` (unit systemd, `~/.local/bin/usblink`, 4 file `.desktop`). |
| `host/usblink_host.cpp` | Chụp output Wayland (wlr-screencopy, shm) → NVENC HEVC/H.264 → socket; nhận cảm ứng → thiết bị uinput `USBLink Virtual Touchscreen`. `--fd N` dùng socket đã bắt tay. Mã thoát: 0 dừng, 2 mất kết nối, 3 mất màn hình, 4 lỗi khởi tạo. |
| `wd_launch.py` | Mở app Android **bên trong cửa sổ giao diện đầy đủ** của Waydroid (giữ `waydroid.active_apps=Waydroid`). `waydroid app launch` chuyển sang chế độ từng-app, để lại cửa sổ chết màu đen. |
| `android/` | App `com.usblink.client` (Java thuần, build bằng `android/build_apk.sh`, không Gradle). `APK_VERSION` trong `usblinkd.py` phải bằng `versionCode` trong manifest để dịch vụ tự cập nhật app. |

## Giao thức (little-endian, qua `localabstract:usblink_v1`)

Điện thoại → PC: `0x10 HELLO` ver u8, w u16, h u16, hz u16, mode u8 · `0x11 TOUCH` n u8 + n×(slot u8, x u16, y u16, pressure u16, major u16), tọa độ chuẩn hóa 0..65535 · `0x12 ACK` · `0x13 PONG` · `0x14 START` mode u8 · `0x15 REQUEST_IDR`.
PC → điện thoại: `0x01 VIDEO_CONFIG` w,h,fps u16 + codec u8 · `0x02 FRAME` ts u64, enc_us u32, len u32, NAL · `0x03 PING` · `0x04 STATUS` len u16 + UTF-8 (`!` đầu chuỗi = lỗi, về menu) · `0x05 MODE` u8.
Mode: 0 menu, 1 game, 2 android, 3 desktop.

## Những điều đã biết (đọc trước khi sửa)

- **Không gỡ `HEADLESS-*`**: gỡ màn ảo làm Caelestia Quickshell crash (Screens.qml). Dịch vụ dùng lại màn ảo có sẵn, đặt cách xa laptop 4000 px để chuột không lạc sang.
- **Hyprland chỉ nhận cú pháp Lua** (`hyprctl eval "hl.dispatch(hl.dsp…)"`); `hyprctl dispatch` kiểu cũ bị bỏ qua âm thầm. `hyprctl eval` in `ok` hoặc `error: …`.
- Waydroid đôi khi kẹt lúc khởi động (SurfaceFlinger không đăng ký, system_server chờ mãi). Dịch vụ chờ 50 s rồi tự `session stop/start` một lần.
- adb server đôi khi không thấy lại điện thoại sau khi cáp chập chờn, dù giao diện ADB vẫn có trên USB. Dịch vụ tự `adb kill-server/start-server` sau 6 s.
- Vivo chặn ghi log của app khi lọc theo tag; xem log app bằng `adb logcat -v time | grep "(<pid>)"`.
- Log: `journalctl --user -u usblinkd`, host: `$XDG_RUNTIME_DIR/usblink-host.log`.
- Gỡ toàn bộ: `usblink uninstall` rồi `adb uninstall com.usblink.client`.
