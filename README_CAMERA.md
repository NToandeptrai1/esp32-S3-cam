# ESP32-S3 Camera Live Stream

Hệ thống camera live streaming sử dụng ESP32-S3 và Python client.

## 🎯 Tính năng

### ESP32-S3 (C Code)
- ✅ Kết nối WiFi tự động
- ✅ Khởi tạo camera OV2640/OV3660
- ✅ HTTP server với 2 endpoints:
  - `/stream` - MJPEG live stream
  - `/capture` - Chụp ảnh đơn
- ✅ Chất lượng VGA (640x480)
- ✅ Auto-reconnect WiFi

### Python Client
- ✅ Nhận và hiển thị live stream
- ✅ Tính FPS real-time
- ✅ Lưu ảnh snapshot (phím 's')
- ✅ Tự động reconnect khi mất kết nối
- ✅ Hiển thị thông tin frame

## 📋 Yêu cầu

### Phần cứng
- ESP32-S3 DevKit với camera module (OV2640 hoặc OV3660)
- Kết nối đúng các pin camera (xem trong `main.c`)

### Phần mềm
- PlatformIO (để build và flash ESP32)
- Python 3.8+ (để chạy client)

## 🚀 Hướng dẫn sử dụng

### Bước 1: Cấu hình WiFi

Mở file `main/main.c` và sửa thông tin WiFi:

```c
#define WIFI_SSID "MUOI CA PHE CN2"  // Tên WiFi của bạn
#define WIFI_PASS "68686868"         // Mật khẩu WiFi
```

### Bước 2: Build và Flash ESP32

```bash
# Build project
pio run

# Flash vào ESP32
pio run --target upload

# Xem log serial để lấy IP address
pio device monitor
```

**Quan trọng:** Ghi lại địa chỉ IP mà ESP32 nhận được (sẽ hiển thị trong serial monitor)

Ví dụ output:
```
I (5234) ESP32_CAM: Đã kết nối WiFi! IP: 192.168.1.150
I (5240) ESP32_CAM: Stream URL: http://192.168.1.150/stream
```

### Bước 3: Cài đặt Python dependencies

```bash
pip install -r requirements.txt
```

### Bước 4: Chạy Python client

Sửa IP trong file `receive_stream.py`:

```python
ESP32_IP = "192.168.1.150"  # Thay bằng IP của ESP32
```

Chạy script:

```bash
python receive_stream.py
```

## ⌨️ Phím tắt

Khi chương trình Python đang chạy:

- **`q`** - Thoát chương trình
- **`s`** - Chụp và lưu ảnh hiện tại
- **`r`** - Kết nối lại stream

## 🔧 Troubleshooting

### ESP32 không kết nối WiFi
1. Kiểm tra SSID và password có đúng không
2. Đảm bảo WiFi là 2.4GHz (ESP32 không hỗ trợ 5GHz)
3. Kiểm tra serial monitor để xem lỗi

### Python không kết nối được
1. Ping thử IP của ESP32: `ping 192.168.1.150`
2. Thử truy cập bằng browser: `http://192.168.1.150/stream`
3. Đảm bảo máy tính và ESP32 cùng mạng WiFi
4. Tắt firewall tạm thời để test

### Camera không khởi tạo
1. Kiểm tra kết nối dây camera
2. Kiểm tra camera pins trong code có đúng với board không
3. Thử reset ESP32

### Stream bị lag
1. Giảm `jpeg_quality` trong `camera_config` (số càng cao = chất lượng càng thấp)
2. Giảm `frame_size` xuống `FRAMESIZE_QVGA` (320x240)
3. Kiểm tra tín hiệu WiFi

## 📊 Cấu hình Camera

Trong file `main.c`, bạn có thể điều chỉnh:

```c
.frame_size = FRAMESIZE_VGA,    // Độ phân giải
.jpeg_quality = 12,              // Chất lượng (0-63, thấp = tốt hơn)
.fb_count = 2,                   // Số frame buffer
```

Các độ phân giải có sẵn:
- `FRAMESIZE_QVGA` - 320x240
- `FRAMESIZE_VGA` - 640x480
- `FRAMESIZE_SVGA` - 800x600
- `FRAMESIZE_XGA` - 1024x768
- `FRAMESIZE_HD` - 1280x720
- `FRAMESIZE_UXGA` - 1600x1200

## 🌐 API Endpoints

Sau khi ESP32 chạy, bạn có thể truy cập:

- **Live Stream:** `http://<ESP32_IP>/stream`
- **Capture Image:** `http://<ESP32_IP>/capture`

Có thể mở trực tiếp trong browser hoặc dùng VLC:
```bash
vlc http://192.168.1.150/stream
```

## 📝 Notes

- Code ESP32 sử dụng ESP-IDF framework
- Stream format: MJPEG (Motion JPEG)
- Port mặc định: 80 (HTTP)
- Camera pins được cấu hình cho FREENOVE ESP32-S3 WROOM

## 🎓 Tham khảo thêm

- [ESP32 Camera Driver](https://github.com/espressif/esp32-camera)
- [ESP-IDF Documentation](https://docs.espressif.com/projects/esp-idf/)
- [OpenCV Python](https://docs.opencv.org/4.x/d6/d00/tutorial_py_root.html)
