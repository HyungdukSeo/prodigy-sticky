# Prodigy Sticky

**Seeed Studio reTerminal Sticky (ESP32-S3R8, 32 MB Flash, 8 MB OPI PSRAM, 800×480 E-Ink, GT911 Touch, LSM6DS3TR-C IMU, microSD)** 전용 올인원 네트워크/터미널/브라우저 펌웨어입니다.

## 주요 기능

1. **Wi-Fi Manager**
   - 2.4 GHz AP 스캔(신호 세기·저장 여부 표시), 다중 프로필 저장(`/prodigy/config.json`), 부팅 시 자동 재연결, NTP 시각 동기화(KST) + PCF8563 RTC 백업.
2. **BLE 무선 키보드 호스트 (NimBLE)**
   - HID 키보드(`0x1812`) 최상단 정렬 + 비연결 잡음 비콘 필터링 + 전체 화면 동적 리스트.
   - 최대 4대 페어링 저장 및 자동 재연결, 터미널 특수키(`Ctrl+A~Z`, `Esc`, `Tab`, 방향키, `PgUp/PgDn`) 지원.
   - BLE 키보드가 없을 때도 모든 입력을 처리할 수 있는 **온스크린 터치 키보드(OSK)** 내장.
3. **Tailscale 하이브리드 VPN (`MicroLink`)**
   - ESP32-S3 온디바이스에서 `ts2021` + WireGuard + STUN/DISCO + DERP 릴레이로 Tailnet(`100.x.y.z`) 직접 접속.
   - **Wi-Fi 연결 시 자동 접속** 기본 활성화(`tailscaleAutoConnect`, 재연결·오류 복구 포함, 수동 중지 시 유지).
   - **Auth Key (`tskey-auth-...`)** 또는 **무키 인터랙티브 로그인(QR 코드 화면 표시 → 스마트폰 승인)** 모두 지원.
   - Tailnet 피어 목록 조회, 원탭 SSH 연결, 및 **클라이언트 Exit Node 지정/해제** (`Set Exit` / `Clr Exit` 또는 BLE 키보드 `X`, 선택 시 외부 트래픽이 WireGuard를 통해 지정된 Exit Node로 라우팅되며 재부팅 후에도 자동 유지).
4. **PePe AI Chat 네이티브 클라이언트 + 실시간 버스 도착 앱 (`Bus`)**
   - **PePe AI Chat 네이티브 앱**: 별도 서버 없이 `http://<Tailscale-IP>:17810/?k=...` 서버에 직접 연결(`/events` 실시간 SSE 스트리밍 + `/api/cmd` 메시지 전송·중지·도구/계획 승인·대화방 전환, 한글 UTF-8 줄바꿈 및 2벌식 입력 지원).
   - **Bus (가장 가까운 버스 정류장 도착 정보)**: 위치 기반 주변 정류장 자동 탐색(서울 OpenAPI / `m.bus.go.kr` 폴백) + 정류장명(한글)/ARS-ID 검색 + 실시간 도착 예정(45초 자동 갱신).
5. **터미널 (SSH2 + Telnet, 최대 10개 프로필)**
   - `IP / Host`, `Port`, `ID`, `Password`, 프로토콜(`SSH2` / `Telnet`)을 최대 **10개**까지 `/prodigy/terminals.json`에 저장하고 원탭 접속.
   - `libssh2` (mbedTLS 백엔드) 기반 SSH2 + RFC854 Telnet + VT100/ANSI 에뮬레이터 + 240줄 스크롤백 + 터치 단축바(`Ctrl+C`, `Type Cmd`, `Tab/Esc`, `Close`).
6. **터치 GUI + 공식 Sticky 화면 제스처 + 메모장(Notes) + AI 음성 메모(한/영 STT)**
   - **AI 버튼 Push-to-Talk 음성 메모 (한국어+영어)**: 어느 화면에서든 물리 **AI 버튼(`GPIO4`)을 누르고 있으면** 즉시 녹음 화면으로 전환되어 PDM 마이크(`16 kHz / 16-bit`)로 녹음하고, 버튼을 떼면 선택한 STT 엔진(**Groq Whisper Large v3 Turbo / OpenAI Whisper / Google Gemini 2.5 Flash / 커스텀 Tailscale Whisper 서버**)으로 한·영 혼용 텍스트를 변환해 `/prodigy/notes/voice_*.txt` 노트에 자동 저장.
   - **공식 Sticky 제스처 & 물리 버튼**: 상단 상태바 아래로 스와이프 → **Quick Settings**, 하단 엣지 위로 스와이프·상단바 탭·볼륨 **`UP+DOWN` 짧게 동시 누름** → **홈 이동**, 볼륨 **`UP+DOWN` 1.8초 길게 누름** → **딥슬립(1분 RTC 시계)**, 좌/우 스와이프 → 앱 전환·뒤로가기.
   - **Notes (메모장)**: microSD `/prodigy/notes/*.txt` 저장, 체크리스트(`[ ]`/`[x]` 터치 토글), OSK·BLE 키보드 한글 2벌식(`Ctrl+Space` 한/영 전환) 입력 지원.
   - GT911 정전식 풀 터치 + 물리 버튼 3개 + LSM6DS3TR-C 6축 IMU 4방향 자동 회전 + 다크 모드 + 상단 상태바(시각, Wi-Fi, Tailscale, BLE, 배터리).
7. **무선 SD 업로드 & 온디바이스 펌웨어 업데이트 (Tailscale / Wi-Fi OTA)**
   - **Settings → `SD Upload Server`**를 ON으로 켜면 포트 `8080` 웹/HTTP 서버가 열려 PC에서 Tailscale IP(`http://100.x.y.z:8080`) 또는 Wi-Fi IP로 접속해 `.bin` 파일(`firmware.bin` 및 통합 `prodigy-sticky-*.bin` 모두 자동 인식)을 microSD(`/prodigy/updates/` 또는 `/apps/`)로 바로 업로드 가능.
   - **Settings → `Firmware Update (SD)`**에서 업로드된 펌웨어의 버전·빌드일을 확인하고 **Update** 버튼으로 반대쪽 OTA 슬롯(`app0 ↔ app1`)에 안전하게 플래싱 후 재부팅 (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 자동 롤백 + 부팅 시 `UP+DOWN` 양방향 슬롯 복구 지원).
   - CLI 원라이너 업로드: `./scripts/flash.sh 100.x.y.z ota`
8. **전원 연동 스마트 하이브리드 화면보호기 & 딥슬립 커버**
   - **USB 전원 연결 시**: 유휴 시간(`1/3/5/10/15/30분`, 기본 5분) 경과 후 대형 디지털 시계 + 날짜 + **SHT40 온습도** + 버스/메모 요약(또는 `/prodigy/photos/*.bmp` 액자 슬라이드쇼) **데스크 화면보호기**로 전환(1분 갱신, Wi-Fi·Tailscale 유지, 터치/키 입력 시 즉시 복귀).
   - **배터리 구동 시**: 유휴 시간 경과 후 무선 통신을 정리하고 **ESP32 Deep Sleep**에 진입하며, 시계 모드에서는 Wi-Fi·BLE·SD·터치를 켠 채 깨우지 않고 **매분 정각(`:00`)에 초저전력으로 약 1.8초만 깨어나 시계·온습도·배터리를 갱신**한 뒤 다시 잠듭니다(배터리 10% 미만 시 자동 정지, `SD Photos` 모드는 무갱신 0전력 액자 유지, 전원 버튼으로 깨우면 직전 앱 복원).
9. **16 GB microSD Sideload & 내장 게임 (`SD Apps`)**
   - **내장 9×9 스도쿠 (1–9)**: `SD Apps` 최상단에서 바로 실행. 유일해 보장 랜덤 퍼즐 생성(`Easy`/`Medium`/`Hard`), 메모(Pencil) 모드, 힌트, 충돌 표시, 세로/가로 반응형 UI, 터치·BLE 키보드 지원 및 `/prodigy/sudoku.json` 자동 저장·이어하기.
   - 32 MB 내장 플래시를 `ota_0` (8 MB Prodigy OS) + `ota_1` (8 MB SD 사이드로드 슬롯) + `spiffs` (15.8 MB LittleFS 폴백)으로 분할.
   - microSD `/apps/*.bin`에 다른 ESP32-S3 펌웨어(예: `sticky-micronotes.bin`, `sticky-os.bin`)를 넣어두면 기기에서 선택해 `ota_1`으로 즉시 사이드로드 전환 실행.
   - **안전 복귀**: 부팅 시 물리 버튼 **`UP + DOWN`**을 누르고 있으면 언제든 `ota_0`(Prodigy Sticky OS)로 복귀.
   - 대용량 한글 비트맵 폰트(`/prodigy/fonts/hangul_16.bin`)를 SD에서 PSRAM으로 온디맨드 로드.

---

## microSD 디렉터리 구성

```text
/prodigy/
  config.json          # Wi-Fi, Tailscale AuthKey/Hostname, Companion URL, UI 설정
  terminals.json       # SSH/Telnet 터미널 프로필 (최대 10개)
  bookmarks.json       # 브라우저 즐겨찾기
  fonts/
    hangul_16.bin      # SD 한글 16x16 비트맵 폰트 (tools/gen_korean_font.py 로 생성)
  logs/                # 세션 로그
/apps/
  *.bin                # SD-OTA 사이드로드 앱 바이너리
```

### SD 한글 폰트 생성 (선택)
```bash
python3 tools/gen_korean_font.py "" hangul_16.bin
# 생성된 hangul_16.bin 을 microSD 의 /prodigy/fonts/hangul_16.bin 에 복사
```

---

## 빌드 및 플래싱

> **주의**: reTerminal Sticky는 반드시 **`DIO` / `40 MHz` / `32MB`**로 플래싱해야 합니다. (`QIO / 80 MHz` 사용 시 부트루프 발생)

```bash
# 빌드만
./scripts/flash.sh "" build

# 최초 전체 설치 (통합 팩토리 이미지 생성 + 0x0 플래싱)
./scripts/flash.sh /dev/cu.usbmodemXXXX full

# 앱 영역(0x10000)만 빠르게 업데이트
./scripts/flash.sh /dev/cu.usbmodemXXXX app

# 시리얼 모니터
pio device monitor -e prodigy_sticky --port /dev/cu.usbmodemXXXX -b 115200
```

---

## Companion 원격 Chromium 브리지 서버 (Web AI Chat용)

Tailscale 내부 서버 또는 PC에서 실행하면 Prodigy Sticky의 Browser(Chrome 모드)가 외부 Web AI Chat 서버를 풀 브라우저로 이용할 수 있습니다. 자세한 내용은 [`companion/README.md`](companion/README.md)를 참고하세요.

```bash
cd companion
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
playwright install chromium
PRODIGY_START_URL="http://100.x.y.z:3000" python server.py
```

---

## 로드맵 (Phase 2)
- 물리 AI 버튼(`GPIO4`) → Claude / Gemini 직접 프로바이더 단축 연동.

## 참고 프로젝트
- [Seeed-Projects/OSHW-reTerminal-Sticky](https://github.com/Seeed-Projects/OSHW-reTerminal-Sticky)
- [Sticky-OS/sticky-os](https://github.com/Sticky-OS/sticky-os)
- [sticky-micronotes](https://github.com/LowFlowIO/sticky-micronotes)
- [CamM2325/microlink](https://github.com/CamM2325/microlink)
- [playmiel/libssh2_esp32](https://github.com/playmiel/libssh2_esp32)
