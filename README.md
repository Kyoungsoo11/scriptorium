# Scriptorium

**인터넷 없이 내 PC에서만 돌아가는 강의·회의 전사 도구 (Windows, 트레이 앱 + CLI + MCP).**

- 오디오·비디오 파일 전사, 마이크 + 컴퓨터 소리 실시간 녹음 전사
- 특정 프로그램 소리만 녹음 (예: 브라우저 강의, Zoom만)
- 화자 분리(기본 끔), 화자 이름 붙이기, SRT/VTT/Markdown/JSON 내보내기, 노트 검색
- 묻는 화면 없는 CLI: 결과는 stdout JSON, 진행은 stderr → 스크립트·AI 에이전트에서 호출하기 좋음
- Claude Desktop·Cursor·Claude Code 등 AI 클라이언트 채팅에서 "이 파일 전사해 줘", "녹음 시작해 줘"로 사용 (표준 stdio MCP 서버 내장)
- 실행 중 네트워크 통신 없음

> 강의 노트 앱 [Alt](https://altalt.io)의 전사 방식을 분석해 오픈소스 부품으로 새로 만든 도구다. Alt의 코드·바이너리·모델은 포함하지 않으며 Alt 개발사와 관계없다.

## 정확도를 높이려면 (권장)

기본 전사 엔진은 **Cohere Transcribe 2 Nano** (`cohere-transcribe-2.0-nano-Q4_K_M.gguf`, 14개 언어 + 자동 감지, 10 ms 단어 타임스탬프)를 사용한다.

1. **전사 문체 선택 (`--style`).** 기본값(`verbatim`)은 말한 내용을 그대로 옮기고, `--style clean`은 "음", "어" 같은 군더더기·반복을 줄여 깔끔하게 정리한다.
   - CLI: `--style clean`
   - 트레이 앱: 새 녹음 → 고급 설정 → **전사 문체**
   - MCP(Claude 등): "군더더기 정리 문체(`style: clean`)로 전사해 줘"
2. **전사본을 정리·요약할 때 강의 자료를 함께 준다.** 전사본을 Claude 등에 넘길 때 같은 회차의 슬라이드·PDF·강의 계획서를 같이 주면, 전문 용어나 고유명사를 자료 기준으로 바로잡고 내용을 자료 구조에 맞춰 정리할 수 있다.

## 설치

[Releases](../../releases)에서 하나를 받는다.

| 파일 | 용도 |
|---|---|
| `scriptorium-<버전>-setup.exe` (권장) | 설치 프로그램. 관리자 권한 불필요, 기본 위치 `%USERPROFILE%\Scriptorium`. 설치 중 **Claude Desktop에 연결** 선택 가능 |
| `scriptorium-<버전>-win-x64.zip` | 설치 없이 압축만 풀어 사용 (`scriptorium.cmd`, `Scriptorium.exe`) |
| `scriptorium-<버전>.mcpb` | Claude Desktop 확장으로만 사용. 더블클릭으로 설치 |

```powershell
scriptorium doctor
```

`"ok":true`가 나오면 준비 완료. 코드 서명이 없어 SmartScreen 경고가 뜨면 "추가 정보 → 실행".
제거해도 노트·녹음(`%USERPROFILE%\.scriptorium`, `문서\Scriptorium`)은 남는다.

**요구 사항**: Windows 10/11 x64 (AVX2 권장), 메모리 2 GB 이상, 디스크 약 530 MB (별도 모델 캐시 불필요). 런타임·모델은 모두 포함되어 있다.

## 트레이 앱

시작 메뉴의 **Scriptorium** (또는 `scriptorium app`). 알림 영역 아이콘으로 상주한다.

- **새 녹음**: 제목, 소리(마이크+컴퓨터 / 컴퓨터만 / 마이크만), 마이크, 스피커, 프로그램, 언어. 고급 설정: 화자 분리, 시간 제한, 전사 문체
- **진행 중**: 녹음별 최근 문장, 일시 정지·재개·정지. 여러 녹음을 동시에 할 수 있다
- 결과는 `문서\Scriptorium\<제목>.wav`와 `<제목>.txt`. 전사본은 녹음 중에도 계속 갱신된다
- 아이콘: 빨간 점 = 녹음 중, 파란 점 = 전사 중. 창을 닫아도 녹음은 계속된다
- CLI·MCP에서 시작한 작업도 앱에 보인다 (자동으로 뜨고, 끝나면 닫힘. 끄려면 `SCRIPTORIUM_NO_GUI=1`)

전사본 형식:

```txt
(00:00)
먼저 개념 정리를 해보고 알고리즘이 무엇인지 살펴보도록 하겠습니다

(00:06)
그리고 컴퓨터 알고리즘의 성능을 …
```

## CLI

| 명령 | 하는 일 |
|---|---|
| `transcribe <파일…>` | 오디오·비디오 파일 전사 |
| `record` | 녹음하며 실시간 전사 |
| `stop` / `pause` / `resume` / `status` | 녹음 제어 (`--id`, `--all`, `--no-wait`, `--timeout`) |
| `notes list\|show\|export\|rename\|delete` | 노트 관리 (`--search`, `--format`, `--out`, `--keep-files`) |
| `speakers rename <noteId> SPEAKER_00 <이름>` | 화자 이름 붙이기 |
| `clean [recordings\|run\|all] [--dry-run]` | 쌓인 녹음 음성·작업 기록 정리 (되돌릴 수 없음) |
| `devices` / `doctor` | 장치·소리 내는 프로그램 목록 / 자가 점검 |
| `app` / `setup-claude` / `mcp` | 트레이 앱 / Claude Desktop 등록 / MCP 서버 |

```powershell
# 파일 전사 → 문서\Scriptorium\3주차.txt (기본 언어 한국어)
scriptorium transcribe 3주차.m4a

# 군더더기 제거 문체로 전사
scriptorium transcribe 3주차.m4a --style clean

# 영어 강의, 자막만 저장
scriptorium transcribe lecture.mp4 --lang en --no-save --out lecture.srt

# 2명 회의, 화자 분리
scriptorium transcribe 회의.m4a --speakers 2 --out 회의.md

# 온라인 강의: 크롬 소리만 90분
scriptorium record --mic none --app chrome.exe --duration 1h30m --title "자료구조 7주차"

# 백그라운드 녹음 후 정지
scriptorium record --detach --title "주간 회의"
scriptorium stop
```

### 주요 옵션

| 옵션 | 설명 | 기본값 |
|---|---|---|
| `--lang <코드\|auto>` | 언어 (14개 지원: `ko`, `en`, `ja`, `zh`, `fr`, `de`, `es`, `it`, `pt`, `nl`, `pl`, `el`, `vi`, `ar`, `auto`) | `ko` |
| `--style <verbatim\|clean>` | 전사 문체 (`verbatim` 원문 그대로 / `clean` 군더더기·반복 제거) | `verbatim` |
| `--diarize`, `--speakers <n>` | 화자 분리 (수를 알면 `--speakers`) | 끔 |
| `--title`, `--output-dir`, `--overwrite` | 결과 파일 이름·폴더·덮어쓰기 | 파일명/시각, `문서\Scriptorium` |
| `--format`, `--out` | `json\|srt\|vtt\|txt\|md\|timed` 출력 | 결과 JSON |
| `--no-save`, `--no-text` | 노트 저장 안 함 / `.txt` 안 씀 | |
| `--stream` | 진행 이벤트를 JSON Lines로 | |
| `--vad-threshold <0~1>` | 말소리 감지 민감도 (작은 목소리 놓치면 0.1, 잡음이 문장이 되면 0.3) | `0.15` |
| `--threads` | CPU 스레드 | 2~4 (자동) |
| `--duration` | 녹음 시간 (`45m`, `1h30m`, `1:30:00`) | 정지할 때까지 |
| `--mic <id\|default\|none>`, `--no-system` | 마이크 선택 / 컴퓨터 소리 끔 | 둘 다 녹음 |
| `--output-device <id>`, `--app <exe\|pid>` | 녹음할 스피커 / 프로그램 (id·exe는 `devices`) | 기본 스피커 전체 |
| `--detach`, `--audio-out`, `--no-audio` | 백그라운드 / WAV 위치 / WAV 안 남김 | |

전역: `--data-dir`, `--models-dir`, `--model`, `--quiet`. 전체 목록은 `scriptorium help`.

**종료 코드**: 0 성공, 1 실행 실패, 2 잘못된 사용법, 3 같은 이름의 `.wav`/`.txt`가 이미 있음.

**결과 JSON**: `noteId`, `title`, `language`, `audioSeconds`, `speakers`, `segments[{start, end, text, speaker}]`(ms) 등. `record`는 `audioPath`, `textPath`, `stopReason`이 추가된다.

## AI 클라이언트에서 쓰기 (MCP)

표준 `stdio` MCP 서버(`scriptorium mcp`)를 내장하고 있어 Claude Desktop뿐 아니라 로컬 `stdio` MCP를 지원하는 클라이언트(Claude Code, Cursor, Windsurf, VS Code, Codex CLI, Gemini CLI, Antigravity 등)와 연결해 쓸 수 있다.

### Claude Desktop

설치 프로그램에서 **Claude Desktop에 연결**을 골랐거나 `.mcpb`를 설치했다면 바로 쓸 수 있다. zip 사용자는:

```powershell
scriptorium setup-claude
```

등록 후 Claude Desktop을 트레이에서 완전히 종료했다가 다시 연다.

### 다른 MCP 클라이언트

클라이언트의 MCP 설정에 아래처럼 등록한다. Windows에서는 `scriptorium.cmd`보다 내장 `node.exe`를 직접 지정하는 편이 호환성이 좋다.

```json
{
  "mcpServers": {
    "scriptorium": {
      "command": "C:\\Users\\<사용자>\\Scriptorium\\runtime\\node.exe",
      "args": ["C:\\Users\\<사용자>\\Scriptorium\\app\\bin\\scriptorium.js", "mcp"]
    }
  }
}
```

- zip을 다른 경로에 풀었다면 `C:\Users\<사용자>\Scriptorium`을 해당 폴더로 바꾼다.
- 소스에서 직접 실행하는 경우 `command`를 `"node"`, `args`를 `["<소스 폴더>\\bin\\scriptorium.js", "mcp"]`로 지정한다.
- 로컬 `stdio` 전용이므로 원격 HTTP URL만 받는 웹 전용 클라이언트에는 직접 연결할 수 없다.

### 사용 예시 및 도구

- "`D:\강의\3주차.m4a` 전사해 줘."
- "크롬 소리만 녹음해 줘. 마이크는 빼고." → "녹음 멈춰."
- "방금 전사본을 첨부한 강의 슬라이드에 맞춰 용어 고치고 정리해 줘."
- "SPEAKER_01은 '김민수'로 바꾸고 자막 파일로 바탕화면에 저장해 줘."

도구: `transcribe_file`, `get_job`, `start_recording`, `control_recording`, `list_recordings`, `list_notes`, `get_transcript`, `export_transcript`, `rename_speaker`, `rename_note`, `list_devices` (모두 `scriptorium_` 접두사). CLI와 같은 데이터 폴더를 쓰므로 노트가 서로 보인다.

## 데이터 위치

| 무엇 | 위치 |
|---|---|
| 녹음·전사본 | `문서\Scriptorium\<제목>.wav`, `.txt` (`SCRIPTORIUM_OUTPUT`) |
| 노트 DB (SQLite) | `%USERPROFILE%\.scriptorium\scriptorium.db` (`SCRIPTORIUM_HOME`) |
| 실행 상태·로그 | `%USERPROFILE%\.scriptorium\run\` |
| 모델 | 프로그램 폴더 `models\` (`SCRIPTORIUM_MODELS`) |

## 성능

AMD Ryzen 7 8845HS, CPU, 기본 옵션(4스레드, Cohere Transcribe 2 Nano `Q4_K_M`) 기준:

- 전사 시간: 녹음 길이의 약 0.06배 (실시간의 약 17배). 1시간 강의 ≈ 3.5분
- 전사 엔진 메모리: 전용(Private) 메모리 피크 약 265 MB (평균 약 205 MB), mmap 가중치 포함 작업 집합 피크 약 565 MB, CPU 사용률 약 20%
- 모델 로드: 메모리 매핑(mmap)으로 약 0.1초, 별도 첫 실행 캐시 변환 없음
- 실시간 녹음: 말한 뒤 보통 30초 안에 문장이 나온다
- 더 빨리: `--threads 8`

## 문제 해결

| 증상 | 해결 |
|---|---|
| 전문 용어·이름이 틀림 | 전사본 정리 시 강의 자료(슬라이드·PDF)를 함께 제공 |
| 작은 목소리가 빠짐 / 잡음이 문장이 됨 | `--vad-threshold 0.1` / `0.3` |
| 다른 언어 녹음이 이상함 | 기본이 한국어. `--lang en` 또는 `--lang auto` |
| 화자 수가 틀림 | `--speakers 2`처럼 지정. 한 명이면 화자 분리 끄기 |
| `--app` 녹음이 무음 | 녹음 중 프로그램이 재시작되면 따라가지 않음. `devices`에서 `"playing":true`인 것 선택 |
| 마이크가 녹음 안 됨 | Windows 설정 → 개인 정보 → 마이크 → 데스크톱 앱 허용 |
| Claude에 도구가 안 보임 | Claude Desktop 완전 종료 후 재실행. `scriptorium setup-claude --dry-run`으로 등록 위치 확인 |
| `doctor`가 모델 없음 / DLL 오류 | zip을 완전히 풀고 폴더 구조(`app\`, `native\`, `runtime\`, `models\`)를 유지 |

## 알려진 한계

- CPU 전용 배포판 (GPU/Vulkan 빌드는 미검증)
- 묶음 안의 다른 언어 문장은 자동 재전사로 메우지만 1.5초 미만 문장은 놓칠 수 있다
- 화자 분리는 한 사람 목소리를 둘로 나누기도 한다 → 수를 알면 `--speakers`
- 특정 프로그램 녹음은 Windows 11(빌드 20348+) 필요
- 동시 녹음 시 모델 가중치는 `mmap`으로 프로세스 간 공유되며, 녹음당 전용 메모리는 약 200~265 MB 수준이다
- 미검증: Windows 10, AVX2 없는 CPU, 3시간 이상 녹음

## 소스에서 빌드

필요: Visual Studio 2022 Build Tools (C++ 데스크톱 개발), Node.js 22.13+, git.

```powershell
git clone https://github.com/Kyoungsoo11/scriptorium; cd scriptorium
git clone --depth 1 --branch v0.6.0 https://github.com/handy-computer/transcribe.cpp vendor/transcribe.cpp
npm install
scripts\build-transcribe.cmd cpu; scripts\build-core.cmd cpu; scripts\build-app.cmd
```

`models\`에 넣을 파일:

| 파일 | 출처 |
|---|---|
| `cohere-transcribe-2.0-nano-Q4_K_M.gguf` | [handy-computer/cohere-transcribe-2.0-nano-gguf](https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf) |
| `silero_vad.onnx` | [sherpa-onnx asr-models](https://github.com/k2-fsa/sherpa-onnx/releases/tag/asr-models) |
| `pyannote-segmentation-3.0.onnx` | sherpa-onnx `speaker-segmentation-models`의 `sherpa-onnx-pyannote-segmentation-3-0` 안 `model.onnx` |
| `3dspeaker_eres2net_base_16k.onnx` | sherpa-onnx `speaker-recongition-models`의 `3dspeaker_speech_eres2net_base_sv_zh-cn_3dspeaker_16k.onnx` |

```powershell
npm test
node scripts/package.js              # dist\ zip, .mcpb
node scripts/package.js --installer  # + setup.exe (Inno Setup 6 필요)
```

## 라이선스

[MIT](LICENSE). 포함된 부품(transcribe.cpp, Cohere Transcribe 2 Nano, sherpa-onnx, ONNX Runtime, Silero VAD, pyannote, 3D-Speaker, Node.js 등)의 라이선스는 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
