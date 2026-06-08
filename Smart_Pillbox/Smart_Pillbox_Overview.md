# Smart Pillbox Overview

## Mục đích
Thiết bị này là một hộp thuốc thông minh sử dụng ESP32 để tự động mở/đóng nắp ngăn thuốc theo giờ và đồng bộ trạng thái với ThingsBoard qua MQTT.

## Phần cứng chính
- ESP32
- RTC DS3231
- LCD I2C 16x2
- 4 servo motor điều khiển nắp ngăn
- Còi (buzzer)
- LED thông báo
- Nút nhấn để xác nhận đã uống thuốc và tắt báo thức

## Chức năng chính
- Lấy thời gian thực từ RTC.
- Hiển thị ngày giờ và trạng thái báo thức trên LCD.
- Kết nối WiFi bằng `WiFiManager`.
- Kết nối MQTT tới ThingsBoard.
- Nhận lệnh RPC từ ThingsBoard để:
  - bật/tắt nắp ngăn thuốc (`setNgan1`..`setNgan4`)
  - xác nhận báo thức đã uống thuốc (`ackAlarm`, `ackAll`)
- Nhận thuộc tính giờ báo thức (`h0..h3`, `m0..m3`) và lưu vào bộ nhớ không mất dữ liệu.
- Mở nắp ngăn thuốc khi đến giờ và báo đèn/còi.
- Đóng nắp tự động sau 10 giây nếu mở thủ công.
- Ghi nhận lịch sử uống thuốc và gửi về ThingsBoard.

## Luồng xử lý
1. `setup()` khởi tạo phần cứng, LCD, RTC, WiFi, MQTT, và tạo ba task FreeRTOS.
2. `TaskAlarm` kiểm tra giờ và điều khiển báo thức, servo, còi, LED, và nút nhấn.
3. `TaskDisplay` cập nhật màn hình LCD mỗi giây.
4. `TaskCloud` quản lý kết nối WiFi/MQTT và đồng bộ dữ liệu với ThingsBoard.

## File nguồn chính
- `src/main.cpp`

## Ghi chú
- Token ThingsBoard được cấu hình trong biến `TOKEN`.
- Các ngăn thuốc được đại diện bởi 4 servo và 4 trạng thái `alarms[i]`.
- Bảng điều khiển ThingsBoard có thể gửi lệnh RPC và cập nhật thuộc tính để cấu hình giờ báo thức.
