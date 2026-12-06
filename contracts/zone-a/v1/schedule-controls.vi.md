# miGarden Zone A · Lịch, khoảng chặn và lượt hẹn

Hợp đồng schedule-controls-v1 mở rộng wire hiện hành của Khu A. Dùng cùng một revision để đổi lịch, policy, khoảng chặn và lượt hẹn, cùng một arbiter firmware để xét START. Các phần thêm vào JSON có [schema mở rộng](schedule-controls.schema.json). Áp dụng schema này cho hai object schedule_controls, kết hợp cùng [wire v1](README.md), kiểm logic trạng thái và provenance tại firmware/adapter.

## Thương lượng khả năng và ACK

Cùng `POST /api/migarden/device/exchange`, HTTPS/auth hiện hành, `protocol: "migarden.zone-a.v1"`. Cả hai extension độc lập. Bo mới tiếp tục header `X-MiGarden-Extension: quiet-health-v1` và thêm header **`X-MiGarden-Schedule-Extension: schedule-controls-v1`**. Request đầu tiên mỗi boot có shape v1. App mới chỉ gửi cấu hình mở rộng cho request có offer này. Một HTTP 200 full exchange hợp lệ có `"schedule_extension":"schedule-controls-v1"` xác nhận server hiểu extension, cho phép bundle có extension ngay trong response đó và dữ liệu mở rộng trong request kế tiếp. App có thể triển khai negotiation trước khi bật tính năng UI. `202 migarden.wait.v1` giữ đúng hai field hiện hành và không cấp capability, config, START, STOP hoặc ACK. Mất echo ở 200, hoặc 422 khi đã gửi field tùy chọn, đưa transport về body tương thích v1. Bo giữ cấu hình đã áp dụng.

Request sau negotiation vẫn mang `protocol,device_id,boot_id,control_epoch,snapshot,reports` và `health` nếu đã thương lượng riêng. Thêm root bắt buộc đủ bốn key dưới đây khi phát dữ liệu tăng cường:

```json
"schedule_controls": {
  "version": "schedule-controls-v1",
  "build_id": "<firmware build ID>",
  "applied": true,
  "active_block": {"config_ref": "cfg-42", "block_id": 3},
  "active_reservation": {"reservation_id": 17, "scheduled_at": "2026-12-06T00:30:00.000Z"}
}
```

`build_id` cùng nguồn build với health. Mỗi trường `active_*` có thể `null`. `active_block` là khớp theo clock cục bộ hiện tại, kể cả khi safety reason cao hơn. `active_reservation` mô tả `snapshot.active_session` nếu nguồn là `reservation`. `applied` báo có phần mở rộng trong revision đang áp dụng. Ghép capability với `device_id/binding_ref/boot_id/build_id` của full exchange đã commit, kiểm freshness. Feature flag ở app xuất bản 3a trước rồi 3b. Offer, echo và snapshot dùng để chọn khả năng và đối soát. Chỉ **report `config_applied` đã commit từ bo cho đúng `config_ref`** xác nhận lần áp dụng mới. `config_rejected` cho biết revision thử áp dụng và lý do. `acked_event_ids` vẫn là ACK của server sau durable validation/dedup. Bo chỉ ACK các ID đã gửi trong chính exchange đó. Replay gửi cùng ID và nội dung. Server ACK không tạo bằng chứng output hay áp dụng.

## Response và config

Các key response v1 giữ nguyên: `protocol,server_time,desired_config,candidates,grants,stops,acked_event_ids,retry_after_seconds`. `extension` vẫn cho quiet-health. `schedule_extension` là echo độc lập. Trong `desired_config`, giữ `config_ref,zone_id,binding_ref,policy,schedule` v1. Thêm đúng một object chứa toàn bộ hai danh sách trong cùng revision:

```json
"schedule_controls": {
  "version": "schedule-controls-v1",
  "timezone": "Asia/Saigon",
  "blocks": [
    {"block_id": 3, "kind": "once", "start_at": "2026-12-03T15:00:00Z", "end_at": "2026-12-05T01:00:00Z"},
    {"block_id": 8, "kind": "weekly", "days_of_week": [5, 7], "start_local_time": "22:00", "duration_minutes": 600}
  ],
  "reservations": [
    {"reservation_id": 17, "at": "2026-12-06T00:30:00Z", "duration_seconds": 180}
  ]
}
```

- `zone-a / zone-a-v1`. `config_ref` immutable, ID v1 tối đa 128 ký tự ASCII nhìn thấy. Mỗi thay đổi, kể cả thêm/xóa/sửa một entry, dùng ref mới và cả hai mảng. Adapter làm CAS khi lưu bản desired và ràng buộc intent/grant với ref được bo báo applied. Retry giữ nguyên ref/nội dung. Tối đa 256 ref được nhận trên journal hiện hành. Giữ ngưỡng hiện hành khi thay đổi chính sách và lịch.
- Tối đa **16 blocks** và **16 reservations** trong mỗi revision. IDs là số nguyên 1…4294967295, unique trong mỗi danh sách. Block ID ổn định khi sửa. ID lượt hẹn mới cấp tăng dần trong một binding, lớn hơn high-water mark đã cấp trên bo (cả khi xóa và khởi động lại). App phải giữ bộ cấp ID qua rollback DB/UI. Các lượt thêm cùng một revision có thể theo thứ tự bất kỳ. Lượt đã xử lý có thể giữ nguyên trong config hoặc bỏ khỏi danh sách, dùng ID mới cho một cơ hội mới. Bo từ chối dùng lại ID đã bỏ hoặc dời lượt đã qua.
- UTC ISO-8601 năm 1970–9999, giây đúng `00`, nếu có phần thập phân thì toàn số 0 (1–9 chữ số), hậu tố `Z` hoặc `+00:00`. Server đổi ngày/giờ Hà Nội sang UTC. Thời gian sự kiện phát ra theo v1, có milliseconds hoặc null nếu chưa biết. Clock adapter ESP32 chỉ tin mốc trong cửa sổ plausibility từ 2024-01-01 đến 2100-01-01 UTC từ nguồn sync/holdover hiện có. `server_time` chỉ là provenance. `once` yêu cầu start < end, bao gồm đầu, loại trừ cuối, có thể qua nhiều ngày. `weekly` dùng UTC+7 cố định, HH:MM 00:00–23:59, ISO thứ 1–7 không lặp, mỗi thứ là ngày bắt đầu; `duration_minutes` là 1…10080, cho phép qua nửa đêm, qua tuần và nhiều ngày. Khi các khoảng cùng khớp, bo chọn block ID nhỏ nhất trong bản applied. Thứ Hai 01:00 có thể khớp khoảng bắt đầu Chủ Nhật 22:00. Tên/lý do do app giữ và tra theo (binding, config_ref, block_id) qua các revision, không gửi lên bo.
- Lượt hẹn có phút tuyệt đối và duration dương bội 15 giây, ≤ `policy.max_session_seconds`. Phút hẹn phải khác nhau trong cùng danh sách. Khi áp dụng, cả phút gốc và phút mới của lượt sửa, cùng phút của lượt mới, phải ở sau phút clock hiện tại và mốc chống replay đã lưu. Lượt tương lai đã xóa được xác nhận bằng config_applied của revision bỏ ID đó. App giữ bằng chứng hủy riêng từ thao tác cấu hình. Cần clock đáng tin cho thay đổi hàng đợi. Lượt unchanged có thể lặp trong bundle. Với hàng đợi không rỗng, lịch v1 đang bật phải là daily/weekly/interval. Khi chuyển v1 once, dùng cùng revision tắt lịch once và chỉ tạo một lượt mới nếu mốc còn ở tương lai.
- Thiếu echo, shape/phiên bản/timezone sai, sai giới hạn, phút trùng, ID đã nghỉ hoặc giờ sửa đã qua đều không thay bundle. Report `INVALID_CONFIG` cho validation, `TIME_UNKNOWN` khi thiếu trusted clock cần cho cập nhật queue, `SCHEDULE_DOWNGRADE` khi một v1 bundle khác định thay config có danh sách. Extension có `blocks:[]` và `reservations:[]` trong revision mới là thao tác xóa rõ ràng; sau khi nhận report bo đã áp dụng, app có thể chuyển về config v1 bằng ref khác. Các revision đổi khi đang chạy được giữ ở desired và đối soát lại khi OFF, như v1.

## Quyết định và lịch sử

| Dấu hiệu | Shape và cách ghép |
| --- | --- |
| Revision đã áp dụng | `config_applied` của bản có extension thêm `payload.schedule_controls: "schedule-controls-v1"`. Top-level `config_ref` là ref trong journal. |
| START bị chặn / phiên bị dừng ở biên | `request_rejected`, `occurrence_decided` hoặc `session_ended` giữ payload v1 và thêm `payload.block: {config_ref, block_id}`, cùng `reason: "BLOCK_WINDOW_ACTIVE"`. `session_ended.payload.outcome: "stopped"`. Top-level `config_ref` của phiên là bản dùng khi START, còn `payload.block.config_ref` chỉ bản dùng để chặn. Phiên đếm thời gian output đã quan sát theo accounting v1. |
| Lượt hẹn | `trigger_source: "reservation"` cho occurrence, phiên và recovery. Thêm `payload.reservation: {reservation_id, scheduled_at}` vào các report nguồn này. `occurrence_decided.payload.occurrence_id: "zone-a.r.<reservation_id>"`, `scheduled_at` top-level payload và metadata trùng nhau. Giữ `disposition` v1: `started/skipped/rejected/unknown`. `session_id/request_id` khi có vẫn là liên kết tới phiên thực thi. |
| Trùng phút với định kỳ | Định kỳ dùng slot trước. Không có lượt hẹn thứ hai trong cùng phút. Lượt hẹn có `skipped/RECURRING_PRIORITY` nếu không có lý do mạnh hơn như STOP, clock/missed hoặc block. Nếu bận ở lượt hẹn riêng, `rejected/BUSY`. |
| Mất giờ, nhảy giờ, bị lỡ, reboot | Giữ no-catch-up. Khi clock đáng tin trở lại, các lượt quá mốc bị bỏ qua với `MISSED_BOUNDARY` hoặc `CLOCK_JUMP` khi quan sát được gián đoạn. Nếu có thể đã mở trước reboot, báo terminal `unknown` theo fence chung. Với lượt chỉ mới armed, kết quả lượt có thể là `unknown/REBOOT_INTERRUPTED`, không tạo started giả. Khi hết chỗ report, firmware giữ mốc đã xử lý để bảo toàn no-replay và tăng evidence gap hiện hành. Bản lỗi critical storage giữ interlock. Trong mất điện cùng hiệu chỉnh lùi thời gian, firmware có mốc bền cuối cùng và mẫu tin cậy đầu boot. Các mốc cũ hơn các bằng chứng này bị loại. Độ dài mất điện mà clock không quan sát được không suy ra từ giờ server. |
| Snapshot mới/cũ | Bản mới báo `snapshot.blocked_reason: "BLOCK_WINDOW_ACTIVE"` nếu đây là cổng cản START hiện tại, kèm `active_block` khi có. Lúc app cũ đang nhận snapshot có phiên lượt hẹn, nguồn được thể hiện ở mức `schedule` theo shape v1. |

Khi mở, bo chốt deadline CLOSE monotonic sớm nhất giữa hết thời lượng và đầu khoảng kế tiếp. Đường xử lý output/STOP chạy deadline độc lập với vòng ghi journal. Với khoảng chặn đã áp dụng, cửa GPIO kiểm lại tuổi mẫu giờ và lần ghi giờ của SDK ngay trong khóa đầu ra. Nếu hiệu chỉnh giờ khiến phiên đang chạy vượt khoảng được phép, bo đóng trước khi SDK công bố giờ mới. Hiệu chỉnh nhỏ còn hợp lệ có thể làm deadline sớm hơn. Clock không đáng tin hoặc bước nhảy dẫn tới đóng có thể được báo là `TIME_UNKNOWN` hoặc `CLOCK_JUMP`. Ngưỡng so lệch clock của phần mở rộng là 750 ms và cơ hội lịch/đặt trước cần nhận biên trong 2 giây. Độ trễ GPIO và van qua hiệu chỉnh giờ cần kiểm trên thiết bị.

STOP vật lý/remote giữ đường riêng và ưu tiên hơn START. Remote có receipt/grant chưa mở cũng vào cùng cổng block. Lịch và nút vẫn được xét trong khoảng chặn. Lịch và lượt hẹn đã xét giữ kết quả, kể cả khi khoảng chặn kết thúc. Mốc phút chung và ID high-water lưu bền cùng config và accounting. Phút đã xử lý không mở lại do edit, reboot, clock hoặc STOP.

## Cặp cũ/mới và rollback

- **App mới + bo cũ:** legacy exchange và cấu hình v1. UI chỉ bật tạo/sửa block/queue khi live build/boot đã xác nhận hỗ trợ. Local safety hiện hành tiếp tục.
- **App cũ + bo mới:** giữ v1 requests và STOP. Reports có metadata mới được giữ nguyên trong journal và chọn gửi trở lại khi có echo. Không tái sử dụng cùng event ID với payload rút gọn. Reports v1 gửi và ACK bình thường dù có reports tăng cường cũ hơn. Khi backlog gần đầy, admission dừng an toàn theo giới hạn cũ. App cũ có thể hiện thông tin thô và thiếu các kết quả tăng cường, nên giữ backend hỗ trợ qua rollback UI.
- **App mới + bo mới:** giữ report và build provenance trên lần nhận bền, cho phép report xuất phát từ boot cũ đến sau. Không dùng thời gian nhận để rewrite revision, source hoặc outcome lịch sử.
- **Quay binary cũ:** bản journal hiện hành đọc được dữ liệu v1. Dữ liệu schedule journal có marker mà binary cũ sẽ từ chối an toàn, thay vì tự dùng base schedule và bỏ qua block. Sau khi đã dùng extension, ưu tiên rollback app hoặc giữ binary hiểu journal. Hạ binary chỉ với bằng chứng tương thích của chính journal/app/bản build. Quy trình nếu journal còn marker/high-water hoặc report mới cần migration bảo toàn accounting, outcome và sequence đã xác minh, ngoài lane này. Dùng journal hiện hành khi đối soát accounting. Phục hồi bản sao cũ mất các lượt đầu ra đã xảy ra sau thời điểm sao lưu. PM/Owner giữ build, nạp và xác nhận OFF/boot/config/journal.
- Giữ `16` report/request, `16` candidate/grant/STOP/ACK mỗi loại, body `24576/16384` byte và frame/log `24/448 KiB`, `512` chưa ACK. Journal tăng tối đa 607 byte cho state extension, 10 byte cho mỗi event có metadata, và xử lý nhiều cơ hội lỡ theo nhóm tối đa bốn record trong một frame. Hai danh sách có tổng tối đa 32 entry. Khi đóng gói response, tổng bytes phải nằm trong cap và STOP được dành chỗ trước. Kiểm cả tổng dung lượng với v1 policy/ledger; measured ESP32 artifact/RAM/cadence là gate của PM. Không thêm service, partition hoặc đường thời gian mới.
