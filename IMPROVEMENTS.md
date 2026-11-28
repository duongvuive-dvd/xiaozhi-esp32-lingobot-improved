# Báo cáo lỗi đã phát hiện & các cải tiến (Bản tách riêng)

Bản mã nguồn này được tách riêng từ `https://github.com/thoikhoabieulop10-spec/xiaozhi-esp32` (không làm thay đổi hay push lên kho gốc) nhằm khắc phục các lỗi logic, xung đột đa luồng, rò rỉ tài nguyên phần cứng và nâng cao trải nghiệm sử dụng cho robot học tiếng Anh **LingoBot / Như Ý**.

---

## 1. Các vấn đề phát hiện trong bản gốc & cách khắc phục

### Mức độ nghiêm trọng (Bug ảnh hưởng trực tiếp tới hoạt động)

1. **Xung đột I2S TX giữa trình phát nhạc SD (`NhuYMusic`) và `AudioService` (`nhuy_music.h`)**
   - **Nguyên nhân**: `WaitForIdle()` và vòng lặp `PlayFile()` chỉ kiểm tra `Application::GetDeviceState() == kDeviceStateIdle`. Tuy nhiên ngay khi trạng thái vừa chuyển về `Idle`, hàng đợi giải mã/phát Opus của `AudioService` vẫn có thể còn frame đang phát dở trên I2S TX. Ngoài ra khi ở trạng thái `kDeviceStateNotifying`, hàm `ToggleChatState()` nếu gọi sẽ tự mở kênh micro nghe thay vì chỉ dừng thông báo.
   - **Khắc phục**: Kiểm tra đồng thời `app.GetDeviceState() == kDeviceStateIdle && app.GetAudioService().IsPlaybackIdle()` cả trong `WaitForIdle()` lẫn vòng lặp `PlayFile()`. Dùng `app.StopListening()` để dừng `kDeviceStateNotifying` an toàn.

2. **Loa không tự tắt nguồn sau khi dừng/tạm dừng phát nhạc (`nhuy_music.h`)**
   - **Nguyên nhân**: `NhuYCodec::EnableOutput(false)` bị chặn bởi `keep_output_on_` trong lúc phát nhạc. Khi kết thúc bài hát hoặc đang Pause, `audio_power_timer_` của `AudioService` có thể đã dừng trước đó nên không bao giờ tự gọi `EnableOutput(false)` để đưa loa về trạng thái ngủ.
   - **Khắc phục**: Chủ động gọi `codec->EnableOutput(false)` khi bài hát kết thúc hoặc chuyển sang trạng thái Pause (nếu `DeviceState == Idle` và `IsPlaybackIdle()`).

3. **Lỗi quét trùng lặp bài hát trên thẻ nhớ FATFS (`nhuy_music.h`)**
   - **Nguyên nhân**: `Scan()` gọi cả `ScanDir(SD_MOUNT "/music")` và `ScanDir(SD_MOUNT "/MUSIC")`. Hệ thống tệp FAT32 trên thẻ SD không phân biệt hoa/thường nên toàn bộ bài hát trong thư mục `music/` bị nhân đôi trong danh sách.
   - **Khắc phục**: Chỉ quét `SD_MOUNT` và `SD_MOUNT "/music"`, bổ sung chống trùng lặp và sắp xếp danh sách bài hát theo thứ tự chữ cái (`std::sort`).

4. **Lỗi đọc file MP3 có thẻ ID3v2 lớn & rớt frame khi giải mã (`nhuy_music.h`)**
   - **Nguyên nhân**: File MP3 có ảnh bìa/tag ID3v2 lớn ở đầu file không được bỏ qua; đồng thời trong vòng lặp giải mã, khi `info.frame_bytes == 0` mà `filled >= kBuf / 2`, code cũ xóa sạch toàn bộ buffer (`filled = 0`) khiến bị mất phần đầu frame nằm ở cuối buffer.
   - **Khắc phục**: Thêm hàm `SkipId3v2()` bỏ qua đúng phần header ID3v2 trước khi giải mã; khi `frame_bytes == 0` sẽ đọc nạp thêm cho đủ `kBuf` trước, và nếu vẫn không thấy sync header mới trượt bỏ phần đầu (giữ lại 2 KB cuối).

5. **Nút "Đổi WiFi" im lặng không hoạt động khi máy đang `Activating` hoặc `Connecting` (`compact_wifi_board_lcd.cc`)**
   - **Nguyên nhân**: `WifiBoard::EnterWifiConfigMode()` từ chối chuyển chế độ nếu trạng thái hiện tại không phải `Starting`, `Idle`, `Listening`, `Speaking`, hoặc `Notifying`.
   - **Khắc phục**: Trong `OnWifi()`, nếu máy đang ở `kDeviceStateActivating` hoặc `kDeviceStateConnecting`, chuyển về `kDeviceStateIdle` trước rồi mới gọi `EnterWifiConfigMode()`; nếu đang ở `kDeviceStateWifiConfiguring` thì hiển thị thông báo rõ ràng.

6. **Cấu hình màn hình `GC9A01` bị gán sau khi đã khởi tạo panel (`compact_wifi_board_lcd.cc`)**
   - **Nguyên nhân**: `panel_config.vendor_config = &gc9107_vendor_config;` bị đặt sau `esp_lcd_panel_mirror(...)` nên hoàn toàn không có tác dụng khi dùng LCD GC9A01.
   - **Khắc phục**: Gán `panel_config.vendor_config` trước khi gọi `esp_lcd_new_panel_gc9a01(...)`.

### Mức độ trung bình (Lỗi trạng thái UI, đồng bộ luồng & cảm ứng)

7. **Xung đột thanh thông báo (`ShowNotification`) với trạng thái phát nhạc (`UpdateMusicStatus`)**
   - **Khắc phục**: Ghi đè `ShowNotification` trên `NhuYDisplay` (kèm `using SpiLcdDisplay::ShowNotification;`) để giữ thời hạn hiển thị thông báo hệ thống (`notif_until_us_`), đồng thời tự khôi phục nhãn phát nhạc/Pause nếu `LvglDisplay::SetStatus()` ẩn mất khi đồng hồ nhảy phút.

8. **Rò rỉ trạng thái `paused_` và spam hàng đợi tắt wake-word (`compact_wifi_board_lcd.cc`)**
   - **Khắc phục**: Chuyển `paused_` thành `std::atomic<bool>`, kiểm tra lại `paused_.load()` bên trong lambda `Schedule()`, giới hạn tần suất kiểm tra tắt wake-word (mỗi 600 ms thay vì 150 ms), tự reset `paused_` và dừng nhạc khi bấm `StartMode()`, `OnMic()`, hoặc nút vật lý `BOOT` (`OnPhysicalChatButton()`).

9. **An toàn cho nút Reset & Đổi WiFi (chống trẻ em bấm nhầm) + chống dội cảm ứng chuyển màn hình**
   - **Khắc phục**: Yêu cầu bấm 2 lần trong vòng 3 giây đối với **Reset** và **Đổi WiFi** (lần 1 hiện thông báo xác nhận); thêm khoảng bảo vệ 250 ms (`view_switch_us_`) khi chuyển giữa Home / Menu / Chat để tránh cảm ứng điện trở kích hoạt nhầm nút vừa hiện ra; bổ sung fallback `esp_restart()` sau 2,5 giây nếu main loop bị treo khi Reset.

10. **Cải thiện cảm ứng XPT2046, bộ nhớ DMA SPI & Resampler (`compact_wifi_board_lcd.cc`, `nhuy_music.h`)**
    - Bảo vệ chia cho 0 trong `MapPoint()`, giảm tần số quét cảm ứng từ 10 ms xuống 25 ms để giảm tranh chấp bus SPI3 dùng chung với màn hình 40 MHz, rút ngắn timeout hiệu chuẩn mỗi điểm từ 30 giây xuống 15 giây.
    - Giảm `max_transfer_sz` của SPI3 từ toàn màn hình (~307 KB) xuống `DISPLAY_WIDTH * 40 * 2` (~38,4 KB) khớp với cơ chế partial refresh của LVGL để tiết kiệm DMA descriptor trong SRAM nội.
    - Dự phòng fallback cấp phát bộ nhớ nếu PSRAM bị phân mảnh (`AllocPreferPsram`), bảo vệ `out_rate <= 0` và `pos < -1.0f` trong bộ resample tuyến tính.

---

## 2. Tính năng bổ sung

- **Tự nhận diện lại thẻ nhớ (`Rescan`)**: Nếu lúc khởi động chưa cắm thẻ SD (hoặc mới rút/cắm thẻ), bấm nút **Nghe nhạc** hoặc gọi MCP `self.music.list` / `self.music.play` sẽ tự thử mount lại SPI2/FATFS và quét lại danh sách bài hát mà không cần khởi động lại mạch.
- **Mở rộng điều khiển nhạc qua giọng nói (`self.music.control`)**: Ngoài 4 công cụ giữ nguyên tương thích (`list`, `play`, `play_random`, `stop`), bổ sung `self.music.control` hỗ trợ `pause`, `resume`, `next`, `stop`.

---

## 3. Hướng dẫn đưa lên một kho GitHub mới riêng biệt & Build firmware

### Đẩy thư mục này lên kho GitHub riêng (không ảnh hưởng link gốc)
1. Tạo một repository mới trống trên GitHub (ví dụ `https://github.com/<tai-khoan-cua-ban>/xiaozhi-esp32-lingobot.git`).
2. Mở terminal trong thư mục `xiaozhi-esp32-improved` (trên máy có cài Git) và chạy:
   ```bash
   git init
   git add .
   git commit -m "Improve NhuY/LingoBot UI, XPT2046 touch, and SD MP3 player"
   git branch -M main
   git remote add origin https://github.com/<tai-khoan-cua-ban>/xiaozhi-esp32-lingobot.git
   git push -u origin main
   ```

### Build firmware bằng ESP-IDF (>= v6.0.1, khuyến nghị `release/v6.1`)
```bash
source /path/to/esp-idf/export.sh
python3 scripts/build.py bread-compact-wifi-lcd --name bread-compact-wifi-lcd
```

---

## 4. Hỗ trợ màn hình 2.8" TFT V1.1 (ILI9341 320×240 nằm ngang)

- **`config.h` & `config.json`**: Cấu hình `CONFIG_LCD_ILI9341_240X320_NO_IPS` xoay ngang `320×240` (`DISPLAY_SWAP_XY=true`, `LCD_RGB_ELEMENT_ORDER_BGR`) và bổ sung variant build `bread-compact-wifi-lcd-ili9341-2.8` (giữ nguyên variant `bread-compact-wifi-lcd` cho màn 4.0" ST7796).
- **`compact_wifi_board_lcd.cc`**:
  - Giao diện `NhuYDisplay` tự nhận biết độ phân giải (`compact_ui_ = LV_HOR_RES <= 320`) để tự co tỷ lệ icon/khuôn mặt, thu gọn thanh nút bấm dưới đáy (`48 px`), khung avatar (`96 px`), menu 4 nút và bong bóng chat vừa khít màn hình `320×240`.
  - Hạ xung SPI của `ILI9341` xuống `20 MHz` (thay vì `40 MHz`) để ổn định tín hiệu qua dây jumper breadboard.
