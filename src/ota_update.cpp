#include "ota_update.h"
#include "ui_core.h"
#include "storage_mgr.h"
#include "tailscale_mgr.h"
#include "wifi_mgr.h"
#include "terminal_app.h"
#include "screensaver.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <SDCardManager.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_app_format.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <cJSON.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include <cstring>
#include <cstdio>
#include <algorithm>
#include <string>
#include <vector>

extern GfxRenderer gRenderer;
extern HalGPIO gGpio;

struct UpdateBinEntry {
  std::string filename;
  std::string fullPath;
  std::string folderTag;  // "updates" or "apps"
  uint32_t sizeBytes = 0;
  uint32_t appOffset = 0;
  uint32_t appSize = 0;
  bool valid = false;
  bool isMerged = false;
  std::string appName;
  std::string appVer;
  std::string appDate;
};

static std::vector<UpdateBinEntry> updateFiles;
static int updateSel = 0;
static bool listScanned = false;
static bool confirmFlash = false;
static std::string otaStatus = "Turn Server ON to play /MUSIC or upload files from phone/PC";

// --- Non-blocking HTTP server state (runs on main task -> zero SPI bus contention!) ---
enum class HttpClientState : uint8_t {
  NONE = 0,
  READ_HEADERS,
  STREAM_UPLOAD,
  STREAM_DOWNLOAD
};

static int listenFd = -1;
static int clientFd = -1;
static HttpClientState clientState = HttpClientState::NONE;
static unsigned long clientLastActivityMs = 0;

static std::string reqHeaderBuf;
static FsFile uploadFile;
static bool uploadFileOpen = false;
static std::string uploadTmpPath;
static std::string uploadFinalPath;
static std::string uploadFileName;
static size_t uploadExpected = 0;
static size_t uploadReceived = 0;
static int uploadLastPctDrawn = -20;

static FsFile dlFile;
static bool dlFileOpen = false;
static size_t dlRemain = 0;
static size_t dlBufOff = 0;
static size_t dlBufLen = 0;

static constexpr size_t UPLOAD_BUF_CAP = 131072;  // 128KB PSRAM absorb buffer for smooth Wi-Fi/TS transfers
static constexpr size_t STREAM_RANGE_CAP = 524288; // 512KB per 206 chunk -> seamless audio + instant skip/UI
static uint8_t* uploadBuf = nullptr;
static size_t uploadBufCap = 0;
static size_t uploadBufUsed = 0;

// --- Embedded Web UI HTML (served at GET /) ---
static const char OTA_WEB_HTML[] = R"HTML(<!DOCTYPE html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Prodigy Sticky — Wi-Fi Music &amp; SD Server</title>
<style>
  body{font-family:-apple-system,system-ui,sans-serif;background:#111;color:#eee;max-width:760px;margin:16px auto;padding:0 14px 40px}
  h1{font-size:1.3rem;margin:4px 0 8px}
  .card{background:#1c1c1e;border:1px solid #333;border-radius:12px;padding:15px;margin:12px 0}
  .meta{color:#aaa;font-size:0.86rem;line-height:1.5}
  .drop{border:2px dashed #555;border-radius:10px;padding:20px;text-align:center;cursor:pointer;margin:12px 0;transition:all .15s}
  .drop.over{border-color:#4da3ff;background:#1a2736}
  button{background:#2d7ff9;color:#fff;border:0;border-radius:7px;padding:8px 13px;font-size:0.9rem;cursor:pointer}
  button:disabled{opacity:0.45;cursor:not-allowed}
  button.sec{background:#2f2f32;color:#eee}
  button.on{background:#2d7ff9;color:#fff}
  button.playbtn{background:#248a3d;padding:5px 10px;font-size:0.82rem;margin-right:4px}
  button.del{background:#a33;padding:5px 9px;font-size:0.8rem}
  select,input[type=text],input[type=password]{background:#222;color:#eee;border:1px solid #444;border-radius:6px;padding:8px 10px;font-size:0.9rem}
  .row{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-top:8px}
  .chips{display:flex;gap:6px;flex-wrap:wrap;margin-top:8px}
  .chip{background:#2c2c2e;color:#ddd;border:1px solid #444;border-radius:14px;padding:4px 11px;font-size:0.8rem;cursor:pointer}
  .chip:hover{border-color:#4da3ff;color:#fff}
  .chip.active{background:#2d7ff9;border-color:#2d7ff9;color:#fff}
  .bar{height:10px;background:#333;border-radius:5px;overflow:hidden;margin-top:10px}
  .bar>div{height:100%;width:0%;background:#34c759;transition:width .15s}
  table{width:100%;border-collapse:collapse;font-size:0.87rem}
  td,th{text-align:left;padding:7px 6px;border-bottom:1px solid #2c2c2e;vertical-align:middle}
  tr.playing{background:#1b2838}
  .ok{color:#34c759}.bad{color:#ff5f56}
  .tag{background:#2c2c2e;padding:2px 6px;border-radius:4px;font-size:0.76rem;display:inline-block}
  .tag.lrc{background:#21402a;color:#6be38c;margin-left:5px}
  .np-title{font-size:1.08rem;font-weight:700;margin-top:6px;word-break:break-word}
  .np-sub{color:#9aa;font-size:0.84rem;margin-top:2px}
  .lyrics{background:#141416;border:1px solid #2c2c2e;border-radius:9px;padding:12px 14px;margin:10px 0;min-height:54px;text-align:center}
  .lyric-cur{font-size:1rem;font-weight:600;color:#fff;line-height:1.45;min-height:1.45em}
  .lyric-nxt{font-size:0.84rem;color:#888;margin-top:4px;min-height:1.2em}
  audio{width:100%;margin-top:8px;height:40px}
  .ctrl-row{display:flex;gap:8px;flex-wrap:wrap;margin-top:10px;align-items:center}
  .ctrl-row button{flex:1;min-width:74px;padding:9px 8px}
</style>
</head>
<body>
<h1>Prodigy Sticky &mdash; Wi-Fi Music Player</h1>
<div class="card meta" id="info">Loading device status...</div>

<div class="card" id="player_card">
  <div style="display:flex;justify-content:space-between;align-items:center">
    <b>Now Playing (Wi-Fi Stream)</b>
    <span id="np_idx" class="meta">0 / 0</span>
  </div>
  <div class="chips" id="play_folders"></div>
  <div class="np-title" id="np_title">트랙을 선택해 재생하세요</div>
  <div class="np-sub" id="np_sub">microSD /MUSIC</div>
  <div class="lyrics" id="lyric_box">
    <div class="lyric-cur" id="lyric_cur">가사 대기 중</div>
    <div class="lyric-nxt" id="lyric_nxt"></div>
  </div>
  <audio id="player" controls preload="metadata"></audio>
  <div class="ctrl-row">
    <button type="button" class="sec" onclick="prevTrack()">&#9198; Prev</button>
    <button type="button" id="pp_btn" onclick="togglePlay()">&#9654; Play</button>
    <button type="button" class="sec" onclick="nextTrack(false)">&#9197; Next</button>
    <button type="button" class="sec" id="shf_btn" onclick="toggleShuffle()">SHF: OFF</button>
    <button type="button" class="on" id="rep_btn" onclick="cycleRepeat()">REP: ALL</button>
  </div>
</div>

<div class="card">
  <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:8px">
    <b>MP3 Music Library (/MUSIC)</b>
    <button class="sec" onclick="loadMusic()" style="padding:5px 10px;font-size:0.82rem">Refresh</button>
  </div>
  <table><thead><tr><th style="width:52px"></th><th>Track</th><th style="width:72px">Size</th><th style="width:52px"></th></tr></thead>
  <tbody id="music_list"><tr><td colspan="4" class="meta">Loading...</td></tr></tbody></table>
</div>

<div class="card">
  <div class="row" style="margin-top:0">
    <label><b>Upload Destination:</b>
      <select id="dir" onchange="onDirChange()">
        <option value="music">MP3 + LRC Music (/MUSIC/폴더명/*.mp3, *.lrc)</option>
        <option value="updates">Firmware Update (/prodigy/updates/)</option>
        <option value="apps">SD Apps Sideload (/apps/)</option>
        <option value="photos">Screensaver Photo (/prodigy/photos/*.bmp)</option>
      </select>
    </label>
  </div>
  <div id="music_opts" style="margin-top:10px">
    <div class="row">
      <input id="music_sub" type="text" placeholder="폴더명 (예: K-Pop, 출근길 — 비우면 /MUSIC 루트)" style="flex:1;min-width:220px">
      <button type="button" class="sec" onclick="document.getElementById('dirpick').click()">폴더 통째로 선택</button>
      <input type="file" id="dirpick" webkitdirectory directory multiple style="display:none">
    </div>
    <div class="chips" id="folder_chips"></div>
  </div>
  <div class="drop" id="drop">
    <span id="drop_lbl">여기를 클릭하거나 <b>.mp3 / .lrc 파일 여러 개 또는 폴더째</b> 드래그&amp;드롭하세요</span>
    <input type="file" id="file" multiple accept=".mp3,.MP3,.lrc,.LRC,.bin,.BIN,.bmp,.BMP" style="display:none">
  </div>
  <div id="chosen" class="meta">선택된 파일 없음</div>
  <div class="row" style="margin-top:10px">
    <button id="btn" disabled>Upload to microSD</button>
    <button id="cancel_btn" type="button" class="del" style="display:none;padding:9px 14px;font-size:0.9rem">중단</button>
    <span id="msg" class="meta"></span>
  </div>
  <div class="bar"><div id="prog"></div></div>
</div>

<div class="card">
  <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:8px">
    <b>Firmware &amp; SD Apps (.bin)</b>
    <button class="sec" onclick="loadStatus()" style="padding:5px 10px;font-size:0.82rem">Refresh</button>
  </div>
  <table><thead><tr><th>File</th><th>Info</th><th>Size</th><th></th></tr></thead>
  <tbody id="list"><tr><td colspan="4" class="meta">Loading...</td></tr></tbody></table>
</div>

<div class="card">
  <b>AI Voice Note STT Settings (Korean + English)</b>
  <div style="display:flex;flex-direction:column;gap:8px;margin-top:10px">
    <select id="stt_prov">
      <option value="groq">Groq Whisper Large v3 Turbo (Free Tier, Fast)</option>
      <option value="openai">OpenAI Whisper / gpt-4o-mini-transcribe</option>
      <option value="gemini">Google Gemini 2.5 Flash (Audio Direct)</option>
      <option value="custom">Custom Whisper Server (e.g. Tailscale PC)</option>
    </select>
    <input id="stt_key" type="password" placeholder="API Key (leave blank to keep existing)">
    <input id="stt_url" type="text" placeholder="Custom URL (optional, e.g. http://100.x.y.z:8000/v1/audio/transcriptions)">
    <input id="stt_model" type="text" placeholder="Model override (optional, blank = default)">
    <div>
      <button onclick="saveStt()">Save STT Config</button>
      <span id="stt_msg" class="meta" style="margin-left:10px"></span>
    </div>
  </div>
</div>

<script>
let queue = []; // [{file, sub}]
let allTracks = [];
let allFolders = [];
let activeFolder = '__ALL__';
let playlist = [];
let curIdx = -1;
let shuffleOn = false;
let repeatMode = 'all'; // 'all' | 'one' | 'off'
let lrcLines = []; // [{t, text}]
let lastLrcIdx = -2;
let playSeq = 0;

const audio = document.getElementById('player');
const ppBtn = document.getElementById('pp_btn');
const shfBtn = document.getElementById('shf_btn');
const repBtn = document.getElementById('rep_btn');
const drop = document.getElementById('drop');
const fin = document.getElementById('file');
const dirpick = document.getElementById('dirpick');
const btn = document.getElementById('btn');
const msg = document.getElementById('msg');
const prog = document.getElementById('prog');

function esc(s){
  return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;');
}

function stripExt(n){ return String(n).replace(/\.mp3$/i, ''); }

function parseLrc(raw){
  const out = [];
  const lines = String(raw || '').split(/\r?\n/);
  const re = /\[(\d{1,2}):(\d{2})(?:[.:](\d{1,3}))?\]/g;
  for(const ln of lines){
    let m, times = [], lastEnd = 0;
    re.lastIndex = 0;
    while((m = re.exec(ln)) !== null){
      const min = parseInt(m[1], 10);
      const sec = parseInt(m[2], 10);
      let ms = 0;
      if(m[3]){
        ms = parseInt(m[3].padEnd(3, '0').slice(0, 3), 10);
      }
      times.push(min * 60 + sec + ms / 1000);
      lastEnd = re.lastIndex;
    }
    const text = ln.slice(lastEnd).trim();
    if(times.length > 0 && text){
      for(const t of times) out.push({t, text});
    }
  }
  out.sort((a, b) => a.t - b.t);
  return out;
}

function updateLyricsUI(curSec){
  if(lrcLines.length === 0) return;
  let idx = -1;
  for(let i=0; i<lrcLines.length; i++){
    if(lrcLines[i].t <= curSec + 0.15) idx = i;
    else break;
  }
  if(idx === lastLrcIdx) return;
  lastLrcIdx = idx;
  const curEl = document.getElementById('lyric_cur');
  const nxtEl = document.getElementById('lyric_nxt');
  if(idx < 0){
    curEl.textContent = '♪ ...';
    nxtEl.textContent = lrcLines[0] ? lrcLines[0].text : '';
  } else {
    curEl.textContent = lrcLines[idx].text;
    nxtEl.textContent = (idx + 1 < lrcLines.length) ? lrcLines[idx + 1].text : '';
  }
}

function rebuildPlaylist(){
  const curPath = (curIdx >= 0 && curIdx < playlist.length) ? playlist[curIdx].path : '';
  playlist = (activeFolder === '__ALL__')
    ? allTracks.slice()
    : allTracks.filter(t => (t.folder || '/') === activeFolder);
  curIdx = curPath ? playlist.findIndex(t => t.path === curPath) : -1;
  renderFolderPills();
  renderMusicTable();
  updateNowPlayingHeader();
}

function renderFolderPills(){
  const box = document.getElementById('play_folders');
  box.innerHTML = '';
  const mk = (label, val) => {
    const s = document.createElement('span');
    s.className = 'chip' + (activeFolder === val ? ' active' : '');
    s.textContent = label;
    s.onclick = () => { activeFolder = val; rebuildPlaylist(); };
    box.appendChild(s);
  };
  mk('All (' + allTracks.length + ')', '__ALL__');
  const counts = {};
  for(const t of allTracks){
    const f = t.folder || '/';
    counts[f] = (counts[f] || 0) + 1;
  }
  Object.keys(counts).sort().forEach(fn => mk(fn + ' (' + counts[fn] + ')', fn));
}

function updateNowPlayingHeader(){
  document.getElementById('np_idx').textContent = (curIdx >= 0 ? (curIdx + 1) : 0) + ' / ' + playlist.length;
  if(curIdx >= 0 && curIdx < playlist.length){
    const t = playlist[curIdx];
    document.getElementById('np_title').textContent = stripExt(t.name);
    document.getElementById('np_sub').textContent = (t.folder ? ('/MUSIC/' + t.folder) : '/MUSIC') +
      ' · ' + (t.size/1024/1024).toFixed(2) + ' MB' + (t.lrc ? ' · LRC' : '');
  }
}

function renderMusicTable(){
  const tb = document.getElementById('music_list');
  if(playlist.length === 0){
    tb.innerHTML = '<tr><td colspan="4" class="meta">/MUSIC 폴더가 비어있습니다. 아래에서 MP3를 업로드하세요.</td></tr>';
    return;
  }
  tb.innerHTML = '';
  playlist.forEach((t, i) => {
    const tr = document.createElement('tr');
    if(i === curIdx) tr.className = 'playing';
    const lrcTag = t.lrc ? '<span class="tag lrc">LRC</span>' : '';
    const fldTag = t.folder ? '<span class="tag">' + esc(t.folder) + '</span> ' : '';
    tr.innerHTML = '<td></td>' +
                   '<td>' + fldTag + '<b>' + esc(stripExt(t.name)) + '</b>' + lrcTag + '</td>' +
                   '<td>' + (t.size/1024/1024).toFixed(2) + ' MB</td>' +
                   '<td></td>';
    const pbtn = document.createElement('button');
    pbtn.className = 'playbtn';
    pbtn.textContent = (i === curIdx && !audio.paused) ? '❚❚' : '▶';
    pbtn.onclick = () => {
      if(i === curIdx) togglePlay();
      else playTrack(i);
    };
    tr.firstChild.appendChild(pbtn);
    const del = document.createElement('button');
    del.className = 'del';
    del.textContent = 'Del';
    del.onclick = () => delFile(t.path);
    tr.lastChild.appendChild(del);
    tb.appendChild(tr);
  });
}

async function playTrack(idx){
  if(idx < 0 || idx >= playlist.length) return;
  const seq = ++playSeq;
  curIdx = idx;
  const t = playlist[curIdx];
  lrcLines = [];
  lastLrcIdx = -2;
  updateNowPlayingHeader();
  renderMusicTable();

  // Release any active audio socket on Sticky BEFORE fetching .lrc so single-socket server responds instantly
  audio.pause();
  audio.removeAttribute('src');
  audio.load();

  const curEl = document.getElementById('lyric_cur');
  const nxtEl = document.getElementById('lyric_nxt');
  if(t.lrc && t.lrc_path){
    curEl.textContent = '가사 불러오는 중...';
    nxtEl.textContent = '';
    try{
      const r = await fetch('/music_file?path=' + encodeURIComponent(t.lrc_path));
      if(seq !== playSeq) return;
      if(r.ok){
        lrcLines = parseLrc(await r.text());
        if(lrcLines.length > 0){
          curEl.textContent = '♪ ...';
          nxtEl.textContent = lrcLines[0].text;
        } else {
          curEl.textContent = '가사 형식 없음';
        }
      }
    }catch(e){
      if(seq !== playSeq) return;
      curEl.textContent = '가사 로드 실패';
    }
  } else {
    curEl.textContent = '가사 없음 (.lrc 파일 없음)';
    nxtEl.textContent = '';
  }
  if(seq !== playSeq) return;

  audio.src = '/music_file?path=' + encodeURIComponent(t.path);
  try{
    await audio.play();
  }catch(e){
    // Autoplay policy or user interrupted
  }
  if('mediaSession' in navigator){
    const raw = stripExt(t.name);
    const parts = raw.split(' - ');
    navigator.mediaSession.metadata = new MediaMetadata({
      title: parts[0] || raw,
      artist: parts.slice(1).join(' - ') || (t.folder || 'Prodigy Sticky'),
      album: 'Prodigy Sticky /MUSIC'
    });
    navigator.mediaSession.setActionHandler('play', () => audio.play());
    navigator.mediaSession.setActionHandler('pause', () => audio.pause());
    navigator.mediaSession.setActionHandler('previoustrack', () => prevTrack());
    navigator.mediaSession.setActionHandler('nexttrack', () => nextTrack(false));
  }
}

function togglePlay(){
  if(playlist.length === 0) return;
  if(curIdx < 0){ playTrack(0); return; }
  if(audio.paused) audio.play().catch(()=>{});
  else audio.pause();
}

function prevTrack(){
  if(playlist.length === 0) return;
  if(audio.currentTime > 3){ audio.currentTime = 0; return; }
  const idx = (curIdx <= 0) ? (playlist.length - 1) : (curIdx - 1);
  playTrack(idx);
}

function nextTrack(fromEnded){
  if(playlist.length === 0) return;
  if(fromEnded && repeatMode === 'one'){
    audio.currentTime = 0;
    audio.play().catch(()=>{});
    return;
  }
  if(shuffleOn && playlist.length > 1){
    let r = curIdx;
    while(r === curIdx) r = Math.floor(Math.random() * playlist.length);
    playTrack(r);
    return;
  }
  if(curIdx + 1 < playlist.length){
    playTrack(curIdx + 1);
  } else if(repeatMode === 'all' || !fromEnded){
    playTrack(0);
  }
}

function toggleShuffle(){
  shuffleOn = !shuffleOn;
  shfBtn.textContent = 'SHF: ' + (shuffleOn ? 'ON' : 'OFF');
  shfBtn.className = shuffleOn ? 'on' : 'sec';
}

function cycleRepeat(){
  repeatMode = (repeatMode === 'all') ? 'one' : ((repeatMode === 'one') ? 'off' : 'all');
  repBtn.textContent = 'REP: ' + repeatMode.toUpperCase();
  repBtn.className = (repeatMode === 'off') ? 'sec' : 'on';
}

audio.addEventListener('play', () => { ppBtn.textContent = '⏸ Pause'; renderMusicTable(); });
audio.addEventListener('pause', () => { ppBtn.textContent = '▶ Play'; renderMusicTable(); });
audio.addEventListener('ended', () => nextTrack(true));
audio.addEventListener('timeupdate', () => updateLyricsUI(audio.currentTime));

function onDirChange(){
  const d = document.getElementById('dir').value;
  const isM = (d === 'music');
  document.getElementById('music_opts').style.display = isM ? 'block' : 'none';
  document.getElementById('drop_lbl').innerHTML = isM
    ? '여기를 클릭하거나 <b>.mp3 / .lrc 파일 여러 개 또는 폴더째</b> 드래그&amp;드롭하세요'
    : '클릭하거나 <b>firmware.bin</b> (또는 Photos용 <b>.bmp</b>) 파일을 드롭하세요';
  fin.accept = isM ? '.mp3,.MP3,.lrc,.LRC' : (d === 'photos' ? '.bmp,.BMP' : '.bin,.BIN');
  fin.multiple = isM;
  queue = [];
  updateChosen();
}

function updateChosen(){
  if(queue.length === 0){
    document.getElementById('chosen').textContent = '선택된 파일 없음';
    btn.disabled = true;
    return;
  }
  const totalKB = queue.reduce((a,x)=>a+x.file.size,0)/1024;
  if(queue.length === 1){
    document.getElementById('chosen').textContent = queue[0].file.name + ' (' + totalKB.toFixed(1) + ' KB)';
  } else {
    document.getElementById('chosen').textContent = queue.length + '개 파일 선택됨 (총 ' + (totalKB/1024).toFixed(2) + ' MB)';
  }
  btn.disabled = false;
  msg.textContent = '';
  prog.style.width = '0%';
}

function pickFiles(fileList, forcedSub){
  const d = document.getElementById('dir').value;
  queue = [];
  let autoFolder = '';
  for(const f of fileList){
    if(f.name.startsWith('.')) continue;
    if(d === 'music' && !/\.(mp3|lrc)$/i.test(f.name)) continue;
    let sub = forcedSub || '';
    if(!sub && f.webkitRelativePath){
      const parts = f.webkitRelativePath.split('/');
      if(parts.length >= 2) sub = parts[0];
    }
    if(!autoFolder && sub) autoFolder = sub;
    queue.push({file: f, sub});
  }
  if(d === 'music' && autoFolder && !document.getElementById('music_sub').value.trim()){
    document.getElementById('music_sub').value = autoFolder;
  }
  updateChosen();
}

async function collectEntries(roots){
  const res = [];
  async function walk(entry, rootFolder){
    if(entry.isFile){
      await new Promise(r => entry.file(f => {
        if(!f.name.startsWith('.') && /\.(mp3|lrc)$/i.test(f.name)) res.push({file:f, sub:rootFolder});
        r();
      }, () => r()));
    } else if(entry.isDirectory){
      const rd = entry.createReader();
      const folderName = rootFolder || entry.name;
      while(true){
        const batch = await new Promise(r => rd.readEntries(r, () => r([])));
        if(!batch || batch.length === 0) break;
        for(const child of batch) await walk(child, folderName);
      }
    }
  }
  for(const ent of roots){
    await walk(ent, '');
  }
  return res;
}

drop.onclick = () => fin.click();
fin.onchange = () => pickFiles(fin.files, '');
dirpick.onchange = () => {
  document.getElementById('dir').value = 'music';
  onDirChange();
  pickFiles(dirpick.files, '');
};
drop.ondragover = e => { e.preventDefault(); drop.classList.add('over'); };
drop.ondragleave = () => drop.classList.remove('over');
drop.ondrop = async e => {
  e.preventDefault();
  drop.classList.remove('over');
  const fallbackFiles = e.dataTransfer.files ? Array.from(e.dataTransfer.files) : [];
  const roots = [];
  if(document.getElementById('dir').value === 'music' && e.dataTransfer.items && e.dataTransfer.items.length){
    for(let i=0; i<e.dataTransfer.items.length; i++){
      const it = e.dataTransfer.items[i];
      const ent = it.webkitGetAsEntry ? it.webkitGetAsEntry() : null;
      if(ent) roots.push(ent);
    }
  }
  if(roots.length > 0){
    const walked = await collectEntries(roots);
    if(walked.length > 0){
      queue = walked;
      const firstSub = walked.find(x => x.sub);
      if(firstSub && !document.getElementById('music_sub').value.trim()){
        document.getElementById('music_sub').value = firstSub.sub;
      }
      updateChosen();
      return;
    }
  }
  pickFiles(fallbackFiles, '');
};

let uploadAbort = false;
let activeXhr = null;
const cancelBtn = document.getElementById('cancel_btn');
cancelBtn.onclick = () => {
  uploadAbort = true;
  if(activeXhr) activeXhr.abort();
};

function uploadOne(item, idx, total, dir, manualSub){
  return new Promise((resolve, reject) => {
    const rawSub = (manualSub || item.sub || '');
    const sub = rawSub.normalize ? rawSub.normalize('NFC') : rawSub;
    const rawName = item.file.name || 'track.mp3';
    const fname = rawName.normalize ? rawName.normalize('NFC') : rawName;
    let url = '/upload?name=' + encodeURIComponent(fname) + '&dir=' + encodeURIComponent(dir);
    if(dir === 'music' && sub) url += '&sub=' + encodeURIComponent(sub);
    const xhr = new XMLHttpRequest();
    activeXhr = xhr;
    const t0 = Date.now();
    let lastAct = t0;
    const stallTimer = setInterval(() => {
      if(Date.now() - lastAct > 30000){
        clearInterval(stallTimer);
        xhr.abort();
      }
    }, 2000);
    const doneWrap = (fn, arg) => { clearInterval(stallTimer); activeXhr = null; fn(arg); };
    xhr.open('POST', url, true);
    xhr.upload.onprogress = e => {
      lastAct = Date.now();
      if(e.lengthComputable){
        const pct = Math.round(e.loaded * 100 / e.total);
        const overall = Math.round(((idx + e.loaded/e.total) / total) * 100);
        prog.style.width = overall + '%';
        const sec = Math.max(0.1, (Date.now() - t0)/1000);
        const kbps = (e.loaded / 1024 / sec).toFixed(0);
        msg.textContent = '[' + (idx+1) + '/' + total + '] ' + fname + ' ' + pct + '% (' + kbps + ' KB/s)';
      }
    };
    xhr.onload = () => {
      if(xhr.status === 200) doneWrap(resolve);
      else doneWrap(reject, 'Error ' + xhr.status + ': ' + xhr.responseText);
    };
    xhr.onerror = () => doneWrap(reject, 'Connection error');
    xhr.onabort = () => doneWrap(reject, uploadAbort ? 'Cancelled' : 'Stalled (30s no data)');
    xhr.send(item.file);
  });
}

btn.onclick = async () => {
  if(queue.length === 0) return;
  audio.pause();
  btn.disabled = true;
  uploadAbort = false;
  cancelBtn.style.display = 'inline-block';
  const dir = document.getElementById('dir').value;
  const manualSub = document.getElementById('music_sub').value.trim();
  const total = queue.length;
  let okCount = 0;
  const failed = [];
  for(let i=0; i<total; i++){
    if(uploadAbort) break;
    let done = false, lastErr = '';
    for(let attempt=0; attempt<3 && !done && !uploadAbort; attempt++){
      try {
        if(attempt > 0){
          msg.textContent = '[' + (i+1) + '/' + total + '] 재시도 ' + attempt + '... ' + queue[i].file.name;
          await new Promise(r => setTimeout(r, 1200));
        }
        await uploadOne(queue[i], i, total, dir, manualSub);
        done = true;
        okCount++;
      } catch(err){
        lastErr = String(err);
      }
    }
    if(!done && !uploadAbort) failed.push(queue[i].file.name + ' (' + lastErr + ')');
    await new Promise(r => setTimeout(r, 120));
  }
  cancelBtn.style.display = 'none';
  prog.style.width = uploadAbort ? prog.style.width : '100%';
  if(uploadAbort){
    msg.textContent = '중단됨 (' + okCount + '/' + total + ' 완료)';
  } else if(failed.length === 0){
    msg.textContent = okCount + '개 파일 업로드 완료!';
    queue = [];
    updateChosen();
  } else {
    msg.textContent = okCount + '/' + total + ' 완료, 실패 ' + failed.length + '개: ' + failed.slice(0, 3).join(', ');
  }
  if(dir === 'music') loadMusic();
  else loadStatus();
  btn.disabled = (queue.length === 0);
};

async function delFile(path){
  if(!confirm('Delete ' + path + '?')) return;
  await fetch('/delete?path=' + encodeURIComponent(path), {method:'POST'});
  if(path.startsWith('/MUSIC/')) loadMusic();
  else loadStatus();
}

async function saveStt(){
  const p = document.getElementById('stt_prov').value;
  const k = document.getElementById('stt_key').value;
  const u = document.getElementById('stt_url').value;
  const m = document.getElementById('stt_model').value;
  const q = '?provider=' + encodeURIComponent(p) + '&key=' + encodeURIComponent(k) +
            '&url=' + encodeURIComponent(u) + '&model=' + encodeURIComponent(m);
  const r = await fetch('/stt_config' + q, {method:'POST'});
  document.getElementById('stt_msg').textContent = r.ok ? 'Saved to microSD!' : 'Save failed';
  document.getElementById('stt_key').value = '';
  loadStatus();
}

async function loadMusic(){
  try{
    const r = await fetch('/music');
    const d = await r.json();
    allFolders = d.folders || [];
    allTracks = d.tracks || [];
    const chips = document.getElementById('folder_chips');
    chips.innerHTML = '';
    allFolders.forEach(fn => {
      const b = document.createElement('span');
      b.className = 'chip';
      b.textContent = fn;
      b.onclick = () => { document.getElementById('music_sub').value = fn; };
      chips.appendChild(b);
    });
    rebuildPlaylist();
  }catch(e){
    document.getElementById('music_list').innerHTML = '<tr><td colspan="4" class="meta">Load error: ' + esc(e) + '</td></tr>';
  }
}

async function loadStatus(){
  try{
    const r = await fetch('/status');
    const d = await r.json();
    if(d.stt_provider) document.getElementById('stt_prov').value = d.stt_provider;
    if(d.stt_url !== undefined) document.getElementById('stt_url').value = d.stt_url;
    if(d.stt_model !== undefined) document.getElementById('stt_model').value = d.stt_model;
    document.getElementById('stt_msg').textContent = d.stt_key_set ? 'API Key: Configured' : 'API Key: Not Set';
    document.getElementById('info').innerHTML =
      '<b>Version:</b> ' + esc(d.version) + ' &nbsp;|&nbsp; <b>Slot:</b> ' + esc(d.slot) +
      ' &nbsp;|&nbsp; <b>SD:</b> ' + (d.sd_ready ? '<span class="ok">Ready</span>' : '<span class="bad">Missing</span>') +
      '<br><b>Tailscale:</b> ' + esc(d.ts_ip || 'Disconnected') + ' &nbsp;|&nbsp; <b>Wi-Fi:</b> ' + esc(d.wifi_ip || 'Disconnected');
    const tb = document.getElementById('list');
    if(!d.files || d.files.length === 0){
      tb.innerHTML = '<tr><td colspan="4" class="meta">No .bin files on microSD yet.</td></tr>';
      return;
    }
    tb.innerHTML = '';
    d.files.forEach(f => {
      const badge = f.valid ? (f.merged ? '<span class="tag ok">MERGED</span>' : '<span class="tag ok">APP</span>')
                            : '<span class="tag bad">INVALID</span>';
      const detail = f.valid ? (esc(f.app_ver) + ' (' + esc(f.app_date) + ')') : 'Not ESP32-S3 app';
      const tr = document.createElement('tr');
      tr.innerHTML = '<td><b>' + esc(f.name) + '</b><br><span class="meta">' + esc(f.path) + '</span></td>' +
                     '<td>' + badge + ' ' + detail + '</td>' +
                     '<td>' + (f.size/1024).toFixed(1) + ' KB</td><td></td>';
      const del = document.createElement('button');
      del.className = 'del';
      del.textContent = 'Del';
      del.onclick = () => delFile(f.path);
      tr.lastChild.appendChild(del);
      tb.appendChild(tr);
    });
  }catch(e){
    document.getElementById('info').textContent = 'Failed to load status: ' + e;
  }
}
onDirChange();
(async () => { await loadMusic(); await loadStatus(); })();
</script>
</body>
</html>)HTML";

// ===========================================================================
// Helpers: Inspect ESP32-S3 Firmware Binary (App-only OR Merged)
// ===========================================================================

static bool inspectBinFile(const std::string& fullPath, const std::string& fname,
                           const std::string& folderTag, UpdateBinEntry& out) {
  out = UpdateBinEntry{};
  out.filename = fname;
  out.fullPath = fullPath;
  out.folderTag = folderTag;

  FsFile f;
  if (!SdMan.openFileForRead("OTA", fullPath.c_str(), f)) return false;
  out.sizeBytes = (uint32_t)f.fileSize();

  auto checkAtOffset = [&](uint32_t off, bool merged) -> bool {
    if (out.sizeBytes < off + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
      return false;
    }
    if (!f.seekSet(off)) return false;
    esp_image_header_t hdr = {};
    esp_image_segment_header_t seg = {};
    esp_app_desc_t desc = {};
    if (f.read(&hdr, sizeof(hdr)) != (int)sizeof(hdr)) return false;
    if (f.read(&seg, sizeof(seg)) != (int)sizeof(seg)) return false;
    if (f.read(&desc, sizeof(desc)) != (int)sizeof(desc)) return false;

    if (hdr.magic == ESP_IMAGE_HEADER_MAGIC &&
        hdr.chip_id == ESP_CHIP_ID_ESP32S3 &&
        desc.magic_word == ESP_APP_DESC_MAGIC_WORD) {
      out.valid = true;
      out.isMerged = merged;
      out.appOffset = off;
      out.appSize = out.sizeBytes - off;
      char buf[40];
      snprintf(buf, sizeof(buf), "%.31s", desc.project_name);
      out.appName = buf;
      snprintf(buf, sizeof(buf), "%.31s", desc.version);
      out.appVer = buf;
      snprintf(buf, sizeof(buf), "%.15s", desc.date);
      out.appDate = buf;
      return true;
    }
    return false;
  };

  // First check standard firmware.bin (app image at offset 0x0),
  // then check merged factory image (bootloader at 0x0, app at 0x10000).
  if (!checkAtOffset(0x0, false)) {
    checkAtOffset(0x10000, true);
  }
  f.close();
  return true;
}

static void scanDirForBins(const char* dirPath, const char* tag) {
  if (!SdMan.exists(dirPath)) return;
  FsFile dir;
  if (!SdMan.openFileForRead("OTA", dirPath, dir)) return;
  FsFile entry;
  char nameBuf[96];
  while (entry.openNext(&dir, O_RDONLY)) {
    if (!entry.isDir()) {
      entry.getName(nameBuf, sizeof(nameBuf));
      std::string fname = nameBuf;
      if (fname.size() > 4 && fname[0] != '.') {
        std::string ext = fname.substr(fname.size() - 4);
        if (ext == ".bin" || ext == ".BIN") {
          std::string full = std::string(dirPath) + "/" + fname;
          UpdateBinEntry item;
          if (inspectBinFile(full, fname, tag, item)) {
            updateFiles.push_back(item);
          }
        }
      }
    }
    entry.close();
  }
  dir.close();
}

void otaUpdateRefreshList() {
  updateFiles.clear();
  listScanned = true;
  confirmFlash = false;

  if (!storageIsSdReady()) {
    otaStatus = "No microSD card detected";
    return;
  }
  if (!SdMan.exists("/prodigy")) SdMan.mkdir("/prodigy");
  if (!SdMan.exists("/prodigy/updates")) SdMan.mkdir("/prodigy/updates");
  if (!SdMan.exists("/apps")) SdMan.mkdir("/apps");

  scanDirForBins("/prodigy/updates", "updates");
  scanDirForBins("/apps", "apps");

  if (updateSel >= (int)updateFiles.size()) updateSel = 0;

  char msg[80];
  snprintf(msg, sizeof(msg), "Found %d .bin file(s) on microSD", (int)updateFiles.size());
  otaStatus = msg;
}

int otaUpdateFileCount() {
  return (int)updateFiles.size();
}

// ===========================================================================
// URL / Filename Helpers
// ===========================================================================

static std::string urlDecode(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i] == '%' && i + 2 < in.size()) {
      char hex[3] = { in[i + 1], in[i + 2], 0 };
      char* end = nullptr;
      long v = strtol(hex, &end, 16);
      if (end && *end == '\0') {
        out.push_back((char)v);
        i += 2;
        continue;
      }
    } else if (in[i] == '+') {
      out.push_back(' ');
      continue;
    }
    out.push_back(in[i]);
  }
  return out;
}

static std::string queryParam(const std::string& query, const char* key) {
  std::string k = std::string(key) + "=";
  size_t pos = 0;
  while (pos < query.size()) {
    size_t amp = query.find('&', pos);
    std::string part = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    if (part.rfind(k, 0) == 0) {
      return urlDecode(part.substr(k.size()));
    }
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  return "";
}

static std::string sanitizeMusicName(const std::string& raw, bool isMp3File) {
  std::string base = raw;
  size_t sl = base.find_last_of("/\\");
  if (sl != std::string::npos) base = base.substr(sl + 1);

  // Preserve UTF-8 (Korean, etc.) while stripping FAT32 illegal characters & control chars
  std::string clean;
  clean.reserve(base.size());
  for (unsigned char uc : base) {
    if (uc < 0x20 || uc == 0x7F) continue;
    if (uc == '\\' || uc == '/' || uc == ':' || uc == '*' ||
        uc == '?' || uc == '"' || uc == '<' || uc == '>' || uc == '|') {
      continue;
    }
    clean.push_back((char)uc);
  }
  while (!clean.empty() && (clean.front() == ' ' || clean.front() == '.')) clean.erase(clean.begin());
  while (!clean.empty() && clean.back() == ' ') clean.pop_back();

  // Safely cap UTF-8 length (~110 bytes) without splitting a multibyte character
  if (clean.size() > 110) {
    size_t cut = 110;
    while (cut > 0 && ((unsigned char)clean[cut] & 0xC0) == 0x80) cut--;
    clean.resize(cut);
  }
  if (clean.empty()) return isMp3File ? "track.mp3" : "";
  if (isMp3File) {
    bool hasMp3 = (clean.size() >= 4) &&
                  (strcasecmp(clean.c_str() + clean.size() - 4, ".mp3") == 0);
    bool hasLrc = (clean.size() >= 4) &&
                  (strcasecmp(clean.c_str() + clean.size() - 4, ".lrc") == 0);
    if (!hasMp3 && !hasLrc) clean += ".mp3";
  }
  return clean;
}

static std::string buildMusicJson() {
  while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
  cJSON* root = cJSON_CreateObject();
  cJSON* folders = cJSON_CreateArray();
  cJSON* tracks = cJSON_CreateArray();

  struct TrackItem {
    std::string folder;
    std::string name;
    std::string path;
    std::string lrcPath;
    uint32_t size = 0;
  };
  std::vector<std::string> folderList;
  std::vector<TrackItem> trackList;

  auto findLrcForMp3 = [](const std::string& mp3Path) -> std::string {
    if (mp3Path.size() <= 4) return "";
    std::string base = mp3Path.substr(0, mp3Path.size() - 4);
    std::string p1 = base + ".lrc";
    if (SdMan.exists(p1.c_str())) return p1;
    std::string p2 = base + ".LRC";
    if (SdMan.exists(p2.c_str())) return p2;
    return "";
  };

  if (storageIsSdReady()) {
    if (!SdMan.exists("/MUSIC")) SdMan.mkdir("/MUSIC");
    FsFile dir;
    if (SdMan.openFileForRead("OTA", "/MUSIC", dir)) {
      FsFile ent;
      char nb[128];
      int totalTracks = 0;
      while (ent.openNext(&dir, O_RDONLY) && totalTracks < 200) {
        ent.getName(nb, sizeof(nb));
        std::string name = nb;
        if (name.empty() || name[0] == '.') { ent.close(); continue; }
        if (ent.isDir()) {
          folderList.push_back(name);
          std::string subPath = "/MUSIC/" + name;
          FsFile sub;
          if (SdMan.openFileForRead("OTA", subPath.c_str(), sub)) {
            FsFile f;
            char fnb[128];
            while (f.openNext(&sub, O_RDONLY) && totalTracks < 200) {
              if (!f.isDir()) {
                f.getName(fnb, sizeof(fnb));
                std::string fn = fnb;
                if (fn.size() > 4 && fn[0] != '.' &&
                    strcasecmp(fn.c_str() + fn.size() - 4, ".mp3") == 0) {
                  TrackItem ti;
                  ti.folder = name;
                  ti.name = fn;
                  ti.path = subPath + "/" + fn;
                  ti.size = (uint32_t)f.fileSize();
                  trackList.push_back(std::move(ti));
                  totalTracks++;
                }
              }
              f.close();
            }
            sub.close();
          }
        } else if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".mp3") == 0) {
          TrackItem ti;
          ti.folder = "";
          ti.name = name;
          ti.path = "/MUSIC/" + name;
          ti.size = (uint32_t)ent.fileSize();
          trackList.push_back(std::move(ti));
          totalTracks++;
        }
        ent.close();
      }
      dir.close();
    }
    for (auto& ti : trackList) {
      ti.lrcPath = findLrcForMp3(ti.path);
    }
  }

  std::sort(folderList.begin(), folderList.end());
  std::sort(trackList.begin(), trackList.end(), [](const TrackItem& a, const TrackItem& b) {
    if (a.folder != b.folder) return a.folder < b.folder;
    return a.name < b.name;
  });

  for (const auto& fn : folderList) {
    cJSON_AddItemToArray(folders, cJSON_CreateString(fn.c_str()));
  }
  for (const auto& ti : trackList) {
    cJSON* it = cJSON_CreateObject();
    cJSON_AddStringToObject(it, "folder", ti.folder.c_str());
    cJSON_AddStringToObject(it, "name", ti.name.c_str());
    cJSON_AddStringToObject(it, "path", ti.path.c_str());
    cJSON_AddNumberToObject(it, "size", (double)ti.size);
    cJSON_AddBoolToObject(it, "lrc", !ti.lrcPath.empty());
    if (!ti.lrcPath.empty()) {
      cJSON_AddStringToObject(it, "lrc_path", ti.lrcPath.c_str());
    }
    cJSON_AddItemToArray(tracks, it);
  }

  cJSON_AddItemToObject(root, "folders", folders);
  cJSON_AddItemToObject(root, "tracks", tracks);
  char* printed = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  std::string res = printed ? printed : "{}";
  if (printed) free(printed);
  return res;
}

static std::string sanitizeUploadFilename(const std::string& raw, bool isPhoto) {
  // Strip any directory components
  std::string base = raw;
  size_t sl = base.find_last_of("/\\");
  if (sl != std::string::npos) base = base.substr(sl + 1);

  std::string clean;
  for (char c : base) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
      clean.push_back(c);
    }
  }
  while (!clean.empty() && clean[0] == '.') clean.erase(clean.begin());
  if (clean.empty()) clean = isPhoto ? "photo.bmp" : "firmware.bin";
  if (clean.size() > 44) clean = clean.substr(clean.size() - 44);
  const char* extLow = isPhoto ? ".bmp" : ".bin";
  const char* extUp  = isPhoto ? ".BMP" : ".BIN";
  if (clean.size() < 4 ||
      (clean.substr(clean.size() - 4) != extLow && clean.substr(clean.size() - 4) != extUp)) {
    clean += extLow;
  }
  return clean;
}

// ===========================================================================
// Non-blocking HTTP Server Implementation
// ===========================================================================

static void sendAllBlocking(int fd, const char* data, size_t len) {
  // Switch briefly to short blocking timeout so complete HTTP response flushes reliably
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  struct timeval tv = { 3, 0 };
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  size_t sent = 0;
  while (sent < len) {
    int n = send(fd, data + sent, len - sent, 0);
    if (n <= 0) break;
    sent += (size_t)n;
  }
  if (flags >= 0) fcntl(fd, F_SETFL, flags);
}

static void sendHttpResponse(int fd, int code, const char* statusText,
                             const char* contentType, const char* body, size_t bodyLen) {
  char hdr[320];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %u\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Connection: close\r\n\r\n",
                      code, statusText, contentType, (unsigned)bodyLen);
  sendAllBlocking(fd, hdr, (size_t)hlen);
  if (body && bodyLen > 0) {
    sendAllBlocking(fd, body, bodyLen);
  }
  // Signal write-half EOF and briefly wait for client FIN so the browser (not ESP32)
  // holds TCP TIME_WAIT — preventing LwIP PCB exhaustion across 100+ consecutive uploads!
  shutdown(fd, SHUT_WR);
  char drain[64];
  unsigned long w0 = millis();
  while (millis() - w0 < 80) {
    int r = recv(fd, drain, sizeof(drain), MSG_DONTWAIT);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) break;
    delay(2);
  }
}

static void closeClientClean(bool abortUpload) {
  if (uploadFileOpen) {
    // Wait briefly if E-Ink SPI is busy before touching SD
    while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
    uploadFile.close();
    uploadFileOpen = false;
    if (abortUpload && !uploadTmpPath.empty()) {
      SdMan.remove(uploadTmpPath.c_str());
    }
  }
  if (dlFileOpen) {
    while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
    dlFile.close();
    dlFileOpen = false;
  }
  if (clientFd >= 0) {
    close(clientFd);
    clientFd = -1;
  }
  clientState = HttpClientState::NONE;
  reqHeaderBuf.clear();
  uploadTmpPath.clear();
  uploadFinalPath.clear();
  uploadFileName.clear();
  uploadExpected = 0;
  uploadReceived = 0;
  uploadBufUsed = 0;
  dlRemain = 0;
  dlBufOff = 0;
  dlBufLen = 0;
}

static void flushUploadBufToSd() {
  if (!uploadFileOpen || uploadBufUsed == 0 || !uploadBuf) return;
  if (gRenderer.isRefreshing()) return;  // Shared SPI safety!
  size_t w = uploadFile.write(uploadBuf, uploadBufUsed);
  if (w != uploadBufUsed) {
    Serial.printf("[OTA-SRV] SD write error (%u/%u)\n", (unsigned)w, (unsigned)uploadBufUsed);
    const char* errMsg = "{\"ok\":false,\"error\":\"SD write failed\"}";
    sendHttpResponse(clientFd, 500, "Internal Server Error", "application/json", errMsg, strlen(errMsg));
    otaStatus = "Upload failed: SD write error";
    closeClientClean(true);
    gScreenDirty = true;
    return;
  }
  uploadBufUsed = 0;
}

static std::string buildStatusJson() {
  while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
  otaUpdateRefreshList();

  cJSON* root = cJSON_CreateObject();
  const esp_partition_t* running = esp_ota_get_running_partition();
  cJSON_AddStringToObject(root, "version", PRODIGY_VERSION);
  cJSON_AddStringToObject(root, "slot", running ? running->label : "unknown");
  cJSON_AddBoolToObject(root, "sd_ready", storageIsSdReady());
  cJSON_AddStringToObject(root, "ts_ip", tailscaleIsConnected() ? tailscaleStatusShort() : "");
  cJSON_AddStringToObject(root, "wifi_ip", wifiMgrIsConnected() ? WiFi.localIP().toString().c_str() : "");
  cJSON_AddStringToObject(root, "stt_provider", gConfig.sttProvider);
  cJSON_AddBoolToObject(root, "stt_key_set", gConfig.sttApiKey[0] != '\0');
  cJSON_AddStringToObject(root, "stt_url", gConfig.sttUrl);
  cJSON_AddStringToObject(root, "stt_model", gConfig.sttModel);

  cJSON* arr = cJSON_CreateArray();
  for (const auto& f : updateFiles) {
    cJSON* it = cJSON_CreateObject();
    cJSON_AddStringToObject(it, "name", f.filename.c_str());
    cJSON_AddStringToObject(it, "path", f.fullPath.c_str());
    cJSON_AddStringToObject(it, "dir", f.folderTag.c_str());
    cJSON_AddNumberToObject(it, "size", (double)f.sizeBytes);
    cJSON_AddBoolToObject(it, "valid", f.valid);
    cJSON_AddBoolToObject(it, "merged", f.isMerged);
    cJSON_AddStringToObject(it, "app_name", f.appName.c_str());
    cJSON_AddStringToObject(it, "app_ver", f.appVer.c_str());
    cJSON_AddStringToObject(it, "app_date", f.appDate.c_str());
    cJSON_AddItemToArray(arr, it);
  }
  cJSON_AddItemToObject(root, "files", arr);

  char* printed = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  std::string res = printed ? printed : "{}";
  if (printed) free(printed);
  return res;
}

static void handleParsedHeaders(const std::string& headers, const char* extraBody, size_t extraLen) {
  size_t lineEnd = headers.find("\r\n");
  if (lineEnd == std::string::npos) {
    const char* msg = "Bad Request";
    sendHttpResponse(clientFd, 400, "Bad Request", "text/plain", msg, strlen(msg));
    closeClientClean(true);
    return;
  }
  std::string reqLine = headers.substr(0, lineEnd);
  size_t sp1 = reqLine.find(' ');
  size_t sp2 = (sp1 != std::string::npos) ? reqLine.find(' ', sp1 + 1) : std::string::npos;
  if (sp1 == std::string::npos || sp2 == std::string::npos) {
    const char* msg = "Bad Request";
    sendHttpResponse(clientFd, 400, "Bad Request", "text/plain", msg, strlen(msg));
    closeClientClean(true);
    return;
  }

  std::string method = reqLine.substr(0, sp1);
  std::string target = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
  std::string path = target;
  std::string query;
  size_t qpos = target.find('?');
  if (qpos != std::string::npos) {
    path = target.substr(0, qpos);
    query = target.substr(qpos + 1);
  }

  // Parse Content-Length, Expect: 100-continue, and Range:
  size_t contentLen = 0;
  bool expect100 = false;
  std::string rangeHdr;
  size_t pos = lineEnd + 2;
  while (pos < headers.size()) {
    size_t next = headers.find("\r\n", pos);
    if (next == std::string::npos || next == pos) break;
    std::string h = headers.substr(pos, next - pos);
    if (strncasecmp(h.c_str(), "Content-Length:", 15) == 0) {
      contentLen = (size_t)strtoul(h.c_str() + 15, nullptr, 10);
    } else if (strncasecmp(h.c_str(), "Expect:", 7) == 0 && strcasestr(h.c_str(), "100-continue")) {
      expect100 = true;
    } else if (strncasecmp(h.c_str(), "Range:", 6) == 0) {
      rangeHdr = h.substr(6);
    }
    pos = next + 2;
  }

  if (method == "OPTIONS") {
    const char* resp =
        "HTTP/1.1 204 No Content\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, HEAD, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, Range\r\n"
        "Connection: close\r\n\r\n";
    sendAllBlocking(clientFd, resp, strlen(resp));
    closeClientClean(false);
    return;
  }

  if (method == "GET" && (path == "/" || path == "/index.html")) {
    sendHttpResponse(clientFd, 200, "OK", "text/html; charset=utf-8", OTA_WEB_HTML, strlen(OTA_WEB_HTML));
    closeClientClean(false);
    return;
  }

  if (method == "GET" && path == "/debug") {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "free_heap", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "max_blk", (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "free_psram", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(root, "bat", gGpio.getBatteryPercentage());
    cJSON_AddStringToObject(root, "wifi_ip", wifiMgrIsConnected() ? WiFi.localIP().toString().c_str() : "");
    cJSON_AddStringToObject(root, "ts_ip", tailscaleIsConnected() ? tailscaleStatusShort() : "");
    cJSON_AddStringToObject(root, "exit_node", tailscaleGetExitNodeIp().c_str());

    std::string tStat;
    std::vector<std::string> tLines;
    terminalGetDebugSnapshot(tStat, tLines);
    cJSON_AddStringToObject(root, "term_status", tStat.c_str());
    cJSON* arr = cJSON_CreateArray();
    for (const auto& l : tLines) cJSON_AddItemToArray(arr, cJSON_CreateString(l.c_str()));
    cJSON_AddItemToObject(root, "term_lines", arr);

    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    std::string js = printed ? printed : "{}";
    if (printed) free(printed);
    sendHttpResponse(clientFd, 200, "OK", "application/json", js.c_str(), js.size());
    closeClientClean(false);
    return;
  }

  if (method == "GET" && path == "/status") {
    std::string js = buildStatusJson();
    sendHttpResponse(clientFd, 200, "OK", "application/json", js.c_str(), js.size());
    closeClientClean(false);
    return;
  }

  if (method == "GET" && path == "/music") {
    std::string js = buildMusicJson();
    sendHttpResponse(clientFd, 200, "OK", "application/json", js.c_str(), js.size());
    closeClientClean(false);
    return;
  }

  if ((method == "GET" || method == "HEAD") && path == "/music_file") {
    std::string reqPath = queryParam(query, "path");
    bool isMp3 = (reqPath.size() > 4 && strcasecmp(reqPath.c_str() + reqPath.size() - 4, ".mp3") == 0);
    bool isLrc = (reqPath.size() > 4 && strcasecmp(reqPath.c_str() + reqPath.size() - 4, ".lrc") == 0);
    bool allowed = (reqPath.rfind("/MUSIC/", 0) == 0) &&
                   (reqPath.find("..") == std::string::npos) &&
                   (isMp3 || isLrc);
    if (!allowed || !storageIsSdReady()) {
      const char* msg = "Invalid music path";
      sendHttpResponse(clientFd, 400, "Bad Request", "text/plain", msg, strlen(msg));
      closeClientClean(false);
      return;
    }

    while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
    if (!SdMan.openFileForRead("OTA", reqPath.c_str(), dlFile)) {
      const char* msg = "File not found";
      sendHttpResponse(clientFd, 404, "Not Found", "text/plain", msg, strlen(msg));
      closeClientClean(false);
      return;
    }
    dlFileOpen = true;
    size_t fileSize = (size_t)dlFile.fileSize();
    const char* mime = isLrc ? "text/plain; charset=utf-8" : "audio/mpeg";

    bool hasRange = false;
    size_t startByte = 0;
    size_t endByte = (fileSize > 0) ? (fileSize - 1) : 0;

    if (!rangeHdr.empty() && fileSize > 0) {
      const char* bpos = strcasestr(rangeHdr.c_str(), "bytes=");
      if (bpos) {
        bpos += 6;
        while (*bpos == ' ') bpos++;
        const char* dash = strchr(bpos, '-');
        if (dash) {
          hasRange = true;
          if (dash == bpos) {
            // Suffix range: bytes=-N
            size_t suffix = (size_t)strtoul(dash + 1, nullptr, 10);
            if (suffix == 0) suffix = 1;
            startByte = (suffix >= fileSize) ? 0 : (fileSize - suffix);
            endByte = fileSize - 1;
          } else {
            startByte = (size_t)strtoul(bpos, nullptr, 10);
            if (*(dash + 1) >= '0' && *(dash + 1) <= '9') {
              endByte = (size_t)strtoul(dash + 1, nullptr, 10);
            } else {
              endByte = fileSize - 1;
            }
          }
          if (startByte >= fileSize) {
            char hdr416[220];
            int hlen = snprintf(hdr416, sizeof(hdr416),
                                "HTTP/1.1 416 Range Not Satisfiable\r\n"
                                "Content-Range: bytes */%u\r\n"
                                "Content-Length: 0\r\n"
                                "Access-Control-Allow-Origin: *\r\n"
                                "Connection: close\r\n\r\n",
                                (unsigned)fileSize);
            sendAllBlocking(clientFd, hdr416, (size_t)hlen);
            closeClientClean(false);
            return;
          }
          if (endByte >= fileSize) endByte = fileSize - 1;
          if (endByte < startByte) endByte = startByte;
          // Cap audio 206 chunks to 512KB so playback is seamless AND the single-socket
          // server frees up immediately between chunks for skip/seek/LRC/upload!
          if (isMp3 && (endByte - startByte + 1) > STREAM_RANGE_CAP) {
            endByte = startByte + STREAM_RANGE_CAP - 1;
          }
        }
      }
    }

    size_t sendLen = (fileSize > 0) ? (endByte - startByte + 1) : 0;
    char hdr[420];
    int hlen = 0;
    if (hasRange) {
      hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 206 Partial Content\r\n"
                      "Content-Type: %s\r\n"
                      "Accept-Ranges: bytes\r\n"
                      "Content-Range: bytes %u-%u/%u\r\n"
                      "Content-Length: %u\r\n"
                      "Cache-Control: no-cache\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Connection: close\r\n\r\n",
                      mime, (unsigned)startByte, (unsigned)endByte, (unsigned)fileSize, (unsigned)sendLen);
    } else {
      hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: %s\r\n"
                      "Accept-Ranges: bytes\r\n"
                      "Content-Length: %u\r\n"
                      "Cache-Control: no-cache\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Connection: close\r\n\r\n",
                      mime, (unsigned)sendLen);
    }
    sendAllBlocking(clientFd, hdr, (size_t)hlen);

    if (method == "HEAD" || sendLen == 0) {
      shutdown(clientFd, SHUT_WR);
      closeClientClean(false);
      return;
    }
    if (startByte > 0 && !dlFile.seekSet(startByte)) {
      closeClientClean(false);
      return;
    }

    dlRemain = sendLen;
    dlBufOff = 0;
    dlBufLen = 0;
    clientState = HttpClientState::STREAM_DOWNLOAD;
    clientLastActivityMs = millis();
    screensaverNoteActivity();
    return;
  }

  if (method == "POST" && path == "/stt_config") {
    std::string p = queryParam(query, "provider");
    std::string k = queryParam(query, "key");
    std::string u = queryParam(query, "url");
    std::string m = queryParam(query, "model");
    if (p == "groq" || p == "openai" || p == "gemini" || p == "custom") {
      strncpy(gConfig.sttProvider, p.c_str(), sizeof(gConfig.sttProvider) - 1);
      gConfig.sttProvider[sizeof(gConfig.sttProvider) - 1] = '\0';
    }
    if (!k.empty()) {
      strncpy(gConfig.sttApiKey, k.c_str(), sizeof(gConfig.sttApiKey) - 1);
      gConfig.sttApiKey[sizeof(gConfig.sttApiKey) - 1] = '\0';
    }
    strncpy(gConfig.sttUrl, u.c_str(), sizeof(gConfig.sttUrl) - 1);
    gConfig.sttUrl[sizeof(gConfig.sttUrl) - 1] = '\0';
    strncpy(gConfig.sttModel, m.c_str(), sizeof(gConfig.sttModel) - 1);
    gConfig.sttModel[sizeof(gConfig.sttModel) - 1] = '\0';
    while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
    bool saved = storageSaveConfig(gConfig);
    gScreenDirty = true;
    const char* msg = saved ? "{\"ok\":true}" : "{\"ok\":false}";
    sendHttpResponse(clientFd, saved ? 200 : 500, saved ? "OK" : "Error",
                     "application/json", msg, strlen(msg));
    closeClientClean(false);
    return;
  }

  if (method == "POST" && path == "/delete") {
    std::string delPath = queryParam(query, "path");
    bool allowed = (delPath.rfind("/prodigy/updates/", 0) == 0 ||
                    delPath.rfind("/apps/", 0) == 0 ||
                    delPath.rfind("/MUSIC/", 0) == 0) &&
                   delPath.find("..") == std::string::npos;
    if (!allowed || !storageIsSdReady()) {
      const char* msg = "{\"ok\":false,\"error\":\"Invalid path\"}";
      sendHttpResponse(clientFd, 400, "Bad Request", "application/json", msg, strlen(msg));
      closeClientClean(false);
      return;
    }
    while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
    bool removed = SdMan.remove(delPath.c_str());
    // If deleting a file inside /MUSIC/<subfolder>/ left the subfolder empty, tidy it up
    if (removed && delPath.rfind("/MUSIC/", 0) == 0) {
      size_t sl = delPath.find_last_of('/');
      if (sl != std::string::npos && sl > 6) {
        std::string par = delPath.substr(0, sl);
        SdMan.rmdir(par.c_str());  // rmdir only succeeds if directory is empty
      }
    } else {
      otaUpdateRefreshList();
    }
    gScreenDirty = true;
    char msg[64];
    snprintf(msg, sizeof(msg), "{\"ok\":%s}", removed ? "true" : "false");
    sendHttpResponse(clientFd, 200, "OK", "application/json", msg, strlen(msg));
    closeClientClean(false);
    return;
  }

  if (method == "POST" && path == "/upload") {
    if (!storageIsSdReady()) {
      const char* msg = "{\"ok\":false,\"error\":\"microSD not ready\"}";
      sendHttpResponse(clientFd, 503, "Service Unavailable", "application/json", msg, strlen(msg));
      closeClientClean(false);
      return;
    }

    std::string dirArg = queryParam(query, "dir");
    std::string nameArg = queryParam(query, "name");
    std::string subArg = queryParam(query, "sub");
    bool isPhoto = (dirArg == "photos");
    bool isMusic = (dirArg == "music");
    size_t minBytes = isMusic ? 16 : 1024;
    size_t maxBytes = isMusic ? (32 * 1024 * 1024) : (8 * 1024 * 1024);
    if (contentLen < minBytes || contentLen > maxBytes) {
      const char* msg = isMusic ? "{\"ok\":false,\"error\":\"Invalid music/LRC size (16B..32MB)\"}"
                                : "{\"ok\":false,\"error\":\"Invalid file size (1KB..8MB)\"}";
      sendHttpResponse(clientFd, 400, "Bad Request", "application/json", msg, strlen(msg));
      closeClientClean(false);
      return;
    }

    std::string fname = isMusic ? sanitizeMusicName(nameArg, true)
                                : sanitizeUploadFilename(nameArg, isPhoto);
    std::string dirPath;
    if (isMusic) {
      std::string subClean = sanitizeMusicName(subArg, false);
      dirPath = subClean.empty() ? "/MUSIC" : ("/MUSIC/" + subClean);
    } else if (isPhoto) {
      dirPath = "/prodigy/photos";
    } else if (dirArg == "apps") {
      dirPath = "/apps";
    } else {
      dirPath = "/prodigy/updates";
    }

    while (gRenderer.isRefreshing()) { gRenderer.pollRefresh(); delay(2); }
    auto ensureDir = [&](const std::string& p) -> bool {
      if (SdMan.exists(p.c_str())) return true;
      if (SdMan.mkdir(p.c_str())) return true;
      SdMan.retryBegin();
      return SdMan.exists(p.c_str()) || SdMan.mkdir(p.c_str());
    };
    bool dirOk = isMusic
                     ? (ensureDir("/MUSIC") && (dirPath == "/MUSIC" || ensureDir(dirPath)))
                     : (ensureDir("/prodigy") && ensureDir(dirPath));
    if (!dirOk) {
      Serial.printf("[OTA-SRV] Failed to create dir: %s\n", dirPath.c_str());
      char emsg[192];
      snprintf(emsg, sizeof(emsg), "{\"ok\":false,\"error\":\"Failed to create SD dir: %s\"}", dirPath.c_str());
      sendHttpResponse(clientFd, 500, "Internal Server Error", "application/json", emsg, strlen(emsg));
      closeClientClean(false);
      return;
    }

    uploadFileName = fname;
    uploadFinalPath = dirPath + "/" + fname;
    uploadTmpPath = uploadFinalPath + ".tmp";
    SdMan.remove(uploadTmpPath.c_str());

    if (!SdMan.openFileForWrite("OTA", uploadTmpPath.c_str(), uploadFile)) {
      SdMan.retryBegin();
      if (!SdMan.openFileForWrite("OTA", uploadTmpPath.c_str(), uploadFile)) {
        Serial.printf("[OTA-SRV] Failed to open SD file: %s\n", uploadTmpPath.c_str());
        char emsg[256];
        snprintf(emsg, sizeof(emsg), "{\"ok\":false,\"error\":\"Failed to open SD file: %s\"}", uploadTmpPath.c_str());
        sendHttpResponse(clientFd, 500, "Internal Server Error", "application/json", emsg, strlen(emsg));
        closeClientClean(false);
        return;
      }
    }
    uploadFileOpen = true;
    uploadExpected = contentLen;
    uploadReceived = 0;
    uploadBufUsed = 0;
    uploadLastPctDrawn = -20;
    clientState = HttpClientState::STREAM_UPLOAD;

    if (expect100) {
      const char* cont = "HTTP/1.1 100 Continue\r\n\r\n";
      sendAllBlocking(clientFd, cont, strlen(cont));
    }

    Serial.printf("[OTA-SRV] Receiving %s (%u bytes) -> %s\n",
                  uploadFileName.c_str(), (unsigned)uploadExpected, uploadFinalPath.c_str());
    char smsg[96];
    snprintf(smsg, sizeof(smsg), "Receiving %s: 0%%", uploadFileName.c_str());
    otaStatus = smsg;
    if (gScreen == AppScreen::OTA_UPDATE) gScreenDirty = true;

    // Consume any body bytes that arrived in the same packet as the headers
    if (extraLen > 0) {
      size_t take = extraLen;
      if (take > uploadExpected) take = uploadExpected;
      if (uploadBuf && take <= uploadBufCap) {
        memcpy(uploadBuf, extraBody, take);
        uploadBufUsed = take;
        uploadReceived = take;
        flushUploadBufToSd();
      } else {
        uploadFile.write((const uint8_t*)extraBody, take);
        uploadReceived = take;
      }
    }
    return;
  }

  const char* msg = "Not Found";
  sendHttpResponse(clientFd, 404, "Not Found", "text/plain", msg, strlen(msg));
  closeClientClean(false);
}

static void finishUploadIfComplete() {
  if (clientState != HttpClientState::STREAM_UPLOAD) return;
  if (uploadReceived < uploadExpected) return;
  if (gRenderer.isRefreshing()) return;  // Wait for SPI to be idle

  flushUploadBufToSd();
  if (!uploadFileOpen) return;  // flush error already handled

  uploadFile.sync();
  uploadFile.close();
  uploadFileOpen = false;

  SdMan.remove(uploadFinalPath.c_str());
  bool renamed = SdMan.rename(uploadTmpPath.c_str(), uploadFinalPath.c_str());

  UpdateBinEntry check;
  bool isPhoto = (uploadFinalPath.rfind("/prodigy/photos/", 0) == 0);
  bool isMusic = (uploadFinalPath.rfind("/MUSIC/", 0) == 0);
  if (renamed && !isPhoto && !isMusic) {
    inspectBinFile(uploadFinalPath, uploadFileName,
                   uploadFinalPath.rfind("/apps/", 0) == 0 ? "apps" : "updates", check);
  } else if (renamed && isPhoto) {
    check.valid = true;
    check.appVer = "BMP Photo";
  } else if (renamed && isMusic) {
    check.valid = true;
    check.appVer = "MP3 Audio";
  }

  char resp[320];
  snprintf(resp, sizeof(resp),
           "{\"ok\":%s,\"path\":\"%s\",\"bytes\":%u,\"valid\":%s,\"merged\":%s,\"app_ver\":\"%s\"}",
           renamed ? "true" : "false",
           uploadFinalPath.c_str(),
           (unsigned)uploadReceived,
           check.valid ? "true" : "false",
           check.isMerged ? "true" : "false",
           check.appVer.c_str());
  sendHttpResponse(clientFd, renamed ? 200 : 500, renamed ? "OK" : "Error",
                   "application/json", resp, strlen(resp));

  Serial.printf("[OTA-SRV] Upload complete: %s (%u bytes, valid=%d, merged=%d, ver=%s)\n",
                uploadFinalPath.c_str(), (unsigned)uploadReceived,
                check.valid ? 1 : 0, check.isMerged ? 1 : 0, check.appVer.c_str());

  std::string doneName = uploadFileName;
  size_t doneBytes = uploadReceived;
  closeClientClean(false);

  if (!isMusic) {
    otaUpdateRefreshList();
    // Auto-select the newly uploaded file
    for (int i = 0; i < (int)updateFiles.size(); i++) {
      if (updateFiles[i].filename == doneName) { updateSel = i; break; }
    }
  }
  char smsg[96];
  snprintf(smsg, sizeof(smsg), "Received %s (%.1f KB) %s",
           doneName.c_str(), doneBytes / 1024.0f, check.valid ? "- Ready!" : "- INVALID!");
  otaStatus = smsg;
  // Avoid triggering 100 E-Ink SPI refreshes during bulk MP3 folder uploads!
  if (!isMusic || gScreen == AppScreen::OTA_UPDATE) {
    gScreenDirty = true;
  }
}

void otaUpdateBegin() {
  // Server stays OFF by default until user enables it in Settings or Firmware Update screen
}

bool otaServerIsRunning() {
  return listenFd >= 0;
}

bool otaServerIsReceiving() {
  return clientState == HttpClientState::STREAM_UPLOAD ||
         clientState == HttpClientState::STREAM_DOWNLOAD;
}

std::string otaServerUrlShort() {
  if (listenFd < 0) return "OFF";
  if (tailscaleIsConnected()) {
    return std::string(tailscaleStatusShort()) + ":" + std::to_string(OTA_HTTP_PORT);
  }
  if (wifiMgrIsConnected()) {
    return std::string(WiFi.localIP().toString().c_str()) + ":" + std::to_string(OTA_HTTP_PORT);
  }
  return "ON (No Net)";
}

void otaServerStart() {
  if (listenFd >= 0) return;

  if (!uploadBuf) {
    uploadBuf = (uint8_t*)heap_caps_malloc(UPLOAD_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (uploadBuf) {
      uploadBufCap = UPLOAD_BUF_CAP;
    } else {
      uploadBuf = (uint8_t*)malloc(8192);
      uploadBufCap = uploadBuf ? 8192 : 0;
    }
  }

  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (fd < 0) {
    otaStatus = "Failed to create server socket";
    gScreenDirty = true;
    return;
  }
  int opt = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(OTA_HTTP_PORT);

  if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
    Serial.printf("[OTA-SRV] bind/listen failed errno=%d\n", errno);
    close(fd);
    otaStatus = "Failed to bind port 8080";
    gScreenDirty = true;
    return;
  }

  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  listenFd = fd;
  // Disable Wi-Fi modem sleep while upload server is ON -> eliminates 100ms DTIM latency!
  esp_wifi_set_ps(WIFI_PS_NONE);
  Serial.printf("[OTA-SRV] Started on port %u (TS=%s, WiFi=%s)\n",
                OTA_HTTP_PORT,
                tailscaleIsConnected() ? tailscaleStatusShort() : "-",
                wifiMgrIsConnected() ? WiFi.localIP().toString().c_str() : "-");
  otaStatus = "Server ON: http://" + otaServerUrlShort();
  gScreenDirty = true;
}

void otaServerStop() {
  closeClientClean(true);
  if (listenFd >= 0) {
    close(listenFd);
    listenFd = -1;
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    Serial.println("[OTA-SRV] Stopped");
  }
  if (uploadBuf) {
    free(uploadBuf);
    uploadBuf = nullptr;
    uploadBufCap = 0;
  }
  otaStatus = "Server OFF";
  gScreenDirty = true;
}

void otaServerToggle() {
  if (otaServerIsRunning()) otaServerStop();
  else otaServerStart();
}

void otaUpdateLoop() {
  if (listenFd < 0) return;

  // Accept incoming client when idle
  if (clientFd < 0) {
    struct sockaddr_in cli = {};
    socklen_t clen = sizeof(cli);
    int cfd = accept(listenFd, (struct sockaddr*)&cli, &clen);
    if (cfd >= 0) {
      int one = 1;
      setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      int rcvBuf = 32768;
      setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
      int sndBuf = 32768;
      setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
      int flags = fcntl(cfd, F_GETFL, 0);
      if (flags >= 0) fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
      clientFd = cfd;
      clientState = HttpClientState::READ_HEADERS;
      clientLastActivityMs = millis();
      screensaverNoteActivity();
      reqHeaderBuf.clear();
    }
    return;
  }

  // Timeout stale client connections (25s with zero bytes received)
  if (millis() - clientLastActivityMs > 25000) {
    Serial.println("[OTA-SRV] Client timed out");
    if (clientState == HttpClientState::STREAM_UPLOAD) {
      otaStatus = "Upload timed out (aborted)";
      gScreenDirty = true;
    }
    closeClientClean(true);
    return;
  }

  if (clientState == HttpClientState::READ_HEADERS) {
    char tmp[1024];
    int n = recv(clientFd, tmp, sizeof(tmp), 0);
    if (n > 0) {
      clientLastActivityMs = millis();
      reqHeaderBuf.append(tmp, (size_t)n);
      size_t hdrEnd = reqHeaderBuf.find("\r\n\r\n");
      if (hdrEnd != std::string::npos) {
        std::string hdrs = reqHeaderBuf.substr(0, hdrEnd + 2);
        const char* bodyPtr = reqHeaderBuf.data() + hdrEnd + 4;
        size_t bodyLen = reqHeaderBuf.size() - (hdrEnd + 4);
        handleParsedHeaders(hdrs, bodyPtr, bodyLen);
        finishUploadIfComplete();
      } else if (reqHeaderBuf.size() > 4096) {
        const char* msg = "Headers Too Large";
        sendHttpResponse(clientFd, 431, "Headers Too Large", "text/plain", msg, strlen(msg));
        closeClientClean(false);
      }
    } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
      closeClientClean(false);
    }
    return;
  }

  if (clientState == HttpClientState::STREAM_UPLOAD) {
    // Drain chunks aggressively per loop tick for fast upload over Tailscale/Wi-Fi
    size_t cap = uploadBuf ? uploadBufCap : 0;
    for (int iter = 0; iter < 32 && clientState == HttpClientState::STREAM_UPLOAD; iter++) {
      if (uploadBufUsed >= cap) {
        flushUploadBufToSd();
        if (uploadBufUsed >= cap) break;  // E-Ink is refreshing, wait for next tick
      }
      size_t remain = uploadExpected - uploadReceived;
      if (remain == 0) break;
      size_t space = cap - uploadBufUsed;
      size_t want = (remain < space) ? remain : space;
      int n = recv(clientFd, uploadBuf + uploadBufUsed, want, 0);
      if (n > 0) {
        clientLastActivityMs = millis();
        screensaverNoteActivity();
        uploadBufUsed += (size_t)n;
        uploadReceived += (size_t)n;
        if (!gRenderer.isRefreshing() && (uploadBufUsed >= 32768 || uploadReceived >= uploadExpected)) {
          flushUploadBufToSd();
        }
      } else if (n == 0) {
        if (uploadReceived < uploadExpected) {
          Serial.printf("[OTA-SRV] Upload truncated (%u/%u)\n",
                        (unsigned)uploadReceived, (unsigned)uploadExpected);
          otaStatus = "Upload disconnected early";
          closeClientClean(true);
          gScreenDirty = true;
        }
        break;
      } else {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
          Serial.printf("[OTA-SRV] recv error errno=%d\n", errno);
          otaStatus = "Upload network error";
          closeClientClean(true);
          gScreenDirty = true;
        }
        break;
      }
    }

    if (clientState == HttpClientState::STREAM_UPLOAD && uploadExpected > 0) {
      int pct = (int)((uint64_t)uploadReceived * 100ULL / uploadExpected);
      if (pct - uploadLastPctDrawn >= 20 && pct < 100) {
        uploadLastPctDrawn = pct;
        char smsg[96];
        snprintf(smsg, sizeof(smsg), "Receiving %s: %d%% (%u/%u KB)",
                 uploadFileName.c_str(), pct,
                 (unsigned)(uploadReceived / 1024), (unsigned)(uploadExpected / 1024));
        otaStatus = smsg;
        if (gScreen == AppScreen::OTA_UPDATE) gScreenDirty = true;
      }
      finishUploadIfComplete();
    }
    return;
  }

  if (clientState == HttpClientState::STREAM_DOWNLOAD) {
    size_t chunkCap = (uploadBuf && uploadBufCap > 0) ? (uploadBufCap > 32768 ? 32768 : uploadBufCap) : 0;
    if (chunkCap == 0 || !dlFileOpen) {
      closeClientClean(false);
      return;
    }
    for (int iter = 0; iter < 32 && clientState == HttpClientState::STREAM_DOWNLOAD; iter++) {
      if (dlBufOff >= dlBufLen) {
        if (dlRemain == 0) {
          shutdown(clientFd, SHUT_WR);
          char drain[32];
          unsigned long w0 = millis();
          while (millis() - w0 < 30) {
            int r = recv(clientFd, drain, sizeof(drain), MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) break;
            delay(1);
          }
          closeClientClean(false);
          break;
        }
        if (gRenderer.isRefreshing()) break;  // Shared SPI2 safety
        size_t want = (dlRemain < chunkCap) ? dlRemain : chunkCap;
        int nr = dlFile.read(uploadBuf, want);
        if (nr <= 0) {
          closeClientClean(false);
          break;
        }
        dlBufOff = 0;
        dlBufLen = (size_t)nr;
        dlRemain -= (size_t)nr;
      }

      size_t avail = dlBufLen - dlBufOff;
      int ns = send(clientFd, uploadBuf + dlBufOff, avail, MSG_DONTWAIT);
      if (ns > 0) {
        dlBufOff += (size_t)ns;
        clientLastActivityMs = millis();
        screensaverNoteActivity();
      } else if (ns < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        // Detect peer FIN while TX window is full (e.g. browser aborted track/seeked)
        char peekByte;
        int pr = recv(clientFd, &peekByte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
          closeClientClean(false);
        }
        break;
      } else {
        closeClientClean(false);
        break;
      }
    }
  }
}

// ===========================================================================
// On-Device SD Firmware Flashing (A/B OTA Slot Safe)
// ===========================================================================

static void flashSelectedUpdate(GfxRenderer& r, HalGPIO& gpio) {
  if (updateSel < 0 || updateSel >= (int)updateFiles.size()) return;
  const UpdateBinEntry entry = updateFiles[updateSel];
  if (!entry.valid) {
    otaStatus = "Invalid ESP32-S3 firmware binary!";
    gScreenDirty = true;
    return;
  }

  // Stop HTTP upload server so no SD writes can interfere
  if (otaServerIsRunning()) otaServerStop();

  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* target = esp_ota_get_next_update_partition(running);
  if (!target) {
    otaStatus = "No inactive OTA partition available!";
    gScreenDirty = true;
    return;
  }
  if (entry.appSize > target->size) {
    otaStatus = "Firmware exceeds 8MB OTA partition!";
    gScreenDirty = true;
    return;
  }

  while (r.isRefreshing()) { r.pollRefresh(); delay(2); }
  FsFile f;
  if (!SdMan.openFileForRead("OTA", entry.fullPath.c_str(), f)) {
    otaStatus = "Failed to open firmware on microSD!";
    gScreenDirty = true;
    return;
  }
  if (entry.appOffset > 0 && !f.seekSet(entry.appOffset)) {
    f.close();
    otaStatus = "Failed to seek app payload offset!";
    gScreenDirty = true;
    return;
  }

  esp_ota_handle_t otaHandle = 0;
  esp_err_t err = esp_ota_begin(target, entry.appSize, &otaHandle);
  if (err != ESP_OK) {
    f.close();
    char emsg[64];
    snprintf(emsg, sizeof(emsg), "esp_ota_begin failed (0x%x)", (unsigned)err);
    otaStatus = emsg;
    gScreenDirty = true;
    return;
  }

  static constexpr size_t CHUNK = 16384;
  uint8_t* buf = (uint8_t*)heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  size_t bufSz = CHUNK;
  if (!buf) {
    buf = (uint8_t*)malloc(4096);
    bufSz = buf ? 4096 : 0;
  }

  uint32_t written = 0;
  int lastPct = -20;
  while (written < entry.appSize && bufSz > 0) {
    size_t want = entry.appSize - written;
    if (want > bufSz) want = bufSz;
    int n = f.read(buf, want);
    if (n <= 0) break;
    err = esp_ota_write(otaHandle, buf, (size_t)n);
    if (err != ESP_OK) break;
    written += (uint32_t)n;

    int pct = (int)((uint64_t)written * 100ULL / entry.appSize);
    if (pct - lastPct >= 20 || pct == 100) {
      lastPct = pct;
      char pmsg[96];
      snprintf(pmsg, sizeof(pmsg), "Flashing -> %s: %d%% (%u/%u KB)",
               target->label, pct, (unsigned)(written / 1024), (unsigned)(entry.appSize / 1024));
      otaStatus = pmsg;
      while (r.isRefreshing()) { r.pollRefresh(); delay(2); }
      drawOtaUpdateScreen(r, gpio);
      r.displayBuffer(HalDisplay::FAST_REFRESH);
    }
  }
  f.close();
  if (buf) free(buf);

  if (err != ESP_OK || written != entry.appSize) {
    esp_ota_abort(otaHandle);
    otaStatus = "Firmware write error! (Previous OS intact)";
    gScreenDirty = true;
    return;
  }

  err = esp_ota_end(otaHandle);
  if (err != ESP_OK) {
    otaStatus = "OTA image validation failed!";
    gScreenDirty = true;
    return;
  }

  err = esp_ota_set_boot_partition(target);
  if (err != ESP_OK) {
    otaStatus = "Failed to switch boot partition!";
    gScreenDirty = true;
    return;
  }

  char doneMsg[96];
  snprintf(doneMsg, sizeof(doneMsg), "Updated to %s! Rebooting into %s...",
           entry.appVer.c_str(), target->label);
  otaStatus = doneMsg;
  while (r.isRefreshing()) { r.pollRefresh(); delay(2); }
  drawOtaUpdateScreen(r, gpio);
  r.displayBuffer(HalDisplay::FAST_REFRESH);
  delay(600);
  esp_restart();
}

// ===========================================================================
// Firmware Update Screen UI
// ===========================================================================

void drawOtaUpdateScreen(GfxRenderer& r, HalGPIO& gpio) {
  if (!listScanned) otaUpdateRefreshList();

  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);
  uiDrawStatusBar(r, gpio, "Wi-Fi Music & Firmware");

  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* nextSlot = esp_ota_get_next_update_partition(running);

  int y = STATUS_BAR_H + 6;
  char line1[96];
  snprintf(line1, sizeof(line1), "Running: v%s (%s -> %s)",
           PRODIGY_VERSION,
           running ? running->label : "?",
           nextSlot ? nextSlot->label : "?");
  uiText(r, FONT_SMALL, 10, y, line1, sw - 20, tc, EpdFontFamily::BOLD);
  y += 20;

  // Upload Server URL banner
  if (otaServerIsRunning()) {
    char url1[96];
    if (tailscaleIsConnected()) {
      snprintf(url1, sizeof(url1), "Tailscale: http://%s:%u", tailscaleStatusShort(), OTA_HTTP_PORT);
    } else {
      snprintf(url1, sizeof(url1), "Tailscale: Not connected");
    }
    uiText(r, FONT_SMALL, 10, y, url1, sw - 20, tc, EpdFontFamily::BOLD);
    y += 19;

    char url2[96];
    if (wifiMgrIsConnected()) {
      snprintf(url2, sizeof(url2), "Wi-Fi LAN: http://%s:%u", WiFi.localIP().toString().c_str(), OTA_HTTP_PORT);
    } else {
      snprintf(url2, sizeof(url2), "Wi-Fi LAN: Not connected");
    }
    uiText(r, FONT_SMALL, 10, y, url2, sw - 20, tc);
    y += 19;
  } else {
    uiText(r, FONT_SMALL, 10, y, "Server: OFF (Tap 'Srv ON' for Wi-Fi Music & Upload)", sw - 20, tc);
    y += 22;
  }

  uiText(r, FONT_SMALL, 10, y, otaStatus.c_str(), sw - 20, tc);
  y += 22;
  uiLine(r, 6, y, sw - 6, y, tc);
  y += 6;

  const int listTop = y;
  const int lineH = 52;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;

  if (updateFiles.empty()) {
    uiText(r, FONT_UI, 14, listTop + 12, "No .bin files on microSD", sw - 28, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 14, listTop + 40, "1. Tap 'Srv ON' below", sw - 28, tc);
    uiText(r, FONT_SMALL, 14, listTop + 62, "2. Open URL on phone/PC to play /MUSIC or upload files", sw - 28, tc);
    uiText(r, FONT_SMALL, 14, listTop + 84, "3. Upload firmware.bin & tap 'Update' to flash", sw - 28, tc);
  } else {
    int startIdx = (updateSel >= maxVis) ? (updateSel - maxVis + 1) : 0;
    for (int i = 0; i < maxVis && (startIdx + i) < (int)updateFiles.size(); i++) {
      int idx = startIdx + i;
      int ry = listTop + i * lineH;
      bool sel = (idx == updateSel);
      const auto& f = updateFiles[idx];
      if (sel) uiFillRect(r, 6, ry, sw - 12, lineH - 4, tc);
      else r.drawRect(6, ry, sw - 12, lineH - 4, tc);

      char topL[80];
      snprintf(topL, sizeof(topL), "%s%s",
               f.valid ? (f.isMerged ? "[M] " : "") : "[!] ",
               f.filename.c_str());
      uiText(r, FONT_UI, 14, ry + 5, topL, sw - 110, sel ? !tc : tc, EpdFontFamily::BOLD);

      char sz[24];
      snprintf(sz, sizeof(sz), "%.0f KB", f.sizeBytes / 1024.0f);
      uiRightText(r, FONT_SMALL, sw - 14, ry + 8, sz, sel ? !tc : tc, EpdFontFamily::REGULAR, 86);

      char sub[96];
      if (f.valid) {
        snprintf(sub, sizeof(sub), "/%s | v%s (%s) %s",
                 f.folderTag.c_str(), f.appVer.c_str(), f.appDate.c_str(),
                 f.isMerged ? "[Merged->App]" : "[App]");
      } else {
        snprintf(sub, sizeof(sub), "/%s | Invalid ESP32-S3 app binary", f.folderTag.c_str());
      }
      uiText(r, FONT_SMALL, 14, ry + 28, sub, sw - 28, sel ? !tc : tc);
    }
  }

  const char* b0 = otaServerIsRunning() ? "Srv OFF" : "Srv ON";
  const char* b3 = confirmFlash ? "Confirm!" : "Update";
  uiDrawBottomBar(r, b0, "Rescan", "Back", b3);
}

void handleOtaUpdateTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      confirmFlash = false;
      otaServerToggle();
    } else if (bar == 1) {
      confirmFlash = false;
      otaUpdateRefreshList();
      gScreenDirty = true;
    } else if (bar == 2) {
      confirmFlash = false;
      gScreen = AppScreen::SETTINGS;
      gScreenDirty = true;
    } else if (bar == 3) {
      if (updateFiles.empty()) return;
      if (!confirmFlash) {
        confirmFlash = true;
        otaStatus = "Tap 'Confirm!' again to flash & reboot";
        gScreenDirty = true;
      } else {
        confirmFlash = false;
        flashSelectedUpdate(r, gGpio);
      }
    }
    return;
  }

  int listTop = STATUS_BAR_H + 6 + 20 + (otaServerIsRunning() ? 38 : 22) + 22 + 6;
  const int lineH = 52;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (updateSel >= maxVis) ? (updateSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      if (idx >= 0 && idx < (int)updateFiles.size()) {
        updateSel = idx;
        confirmFlash = false;
        gScreenDirty = true;
      }
    }
  }
}

void handleOtaUpdateKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) {
    confirmFlash = false;
    gScreen = AppScreen::SETTINGS;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_UP && !updateFiles.empty()) {
    updateSel = (updateSel + (int)updateFiles.size() - 1) % (int)updateFiles.size();
    confirmFlash = false;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN && !updateFiles.empty()) {
    updateSel = (updateSel + 1) % (int)updateFiles.size();
    confirmFlash = false;
    gScreenDirty = true;
  } else if ((ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') && !updateFiles.empty()) {
    if (!confirmFlash) {
      confirmFlash = true;
      otaStatus = "Press Enter again to flash & reboot";
      gScreenDirty = true;
    } else {
      confirmFlash = false;
      flashSelectedUpdate(gRenderer, gGpio);
    }
  }
}
