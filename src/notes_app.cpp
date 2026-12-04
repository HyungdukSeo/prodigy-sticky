#include "notes_app.h"
#include "ui_core.h"
#include "osk.h"
#include "korean_font.h"
#include "storage_mgr.h"
#include "hangul_ime.h"

#include <Arduino.h>
#include <SDCardManager.h>
#include <LittleFS.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

struct NoteMeta {
  std::string filename;  // e.g. "note_001.txt"
  std::string title;     // first non-empty line
  int lineCount = 0;
  size_t bytes = 0;
};

static std::vector<NoteMeta> noteList;
static int noteListSel = 0;
static bool deleteConfirm = false;

// Active editor state
static std::string activeFile;
static std::string activeContent;
static bool activeDirty = false;
static int editScroll = 0;
static std::string noteToast;
static unsigned long noteToastUntilMs = 0;
static bool editKoreanMode = false;
static HangulIme editIme;

static const char* NOTES_DIR = "/prodigy/notes";

static void setNoteToast(const std::string& msg) {
  noteToast = msg;
  noteToastUntilMs = millis() + 2500;
  gScreenDirty = true;
}

static std::string fullNotePath(const std::string& fname) {
  return std::string(NOTES_DIR) + "/" + fname;
}

static bool writeNoteFile(const std::string& fname, const std::string& content) {
  if (storageIsSdReady()) {
    SdMan.mkdir("/prodigy", true);
    SdMan.mkdir(NOTES_DIR, true);
  } else if (storageIsLittleFsReady()) {
    LittleFS.mkdir("/prodigy");
    LittleFS.mkdir(NOTES_DIR);
  }
  return storageWriteFile(fullNotePath(fname).c_str(), content.data(), content.size());
}

static bool readNoteFile(const std::string& fname, std::string& out) {
  return storageReadFile(fullNotePath(fname).c_str(), out);
}

static void deleteNoteFile(const std::string& fname) {
  std::string p = fullNotePath(fname);
  if (storageIsSdReady()) SdMan.remove(p.c_str());
  if (storageIsLittleFsReady() && LittleFS.exists(p.c_str())) LittleFS.remove(p.c_str());
}

static NoteMeta parseNoteMeta(const std::string& fname, const std::string& content) {
  NoteMeta m;
  m.filename = fname;
  m.bytes = content.size();
  m.lineCount = 1;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    std::string line = (nl == std::string::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (m.title.empty() && !line.empty()) m.title = line;
    if (nl == std::string::npos) break;
    m.lineCount++;
    pos = nl + 1;
  }
  if (m.title.empty()) m.title = fname;
  return m;
}

void notesRefreshList() {
  noteList.clear();
  deleteConfirm = false;

  if (storageIsSdReady()) {
    SdMan.mkdir("/prodigy", true);
    SdMan.mkdir(NOTES_DIR, true);
    FsFile dir = SdMan.open(NOTES_DIR);
    if (dir && dir.isDirectory()) {
      FsFile entry;
      while (entry.openNext(&dir, O_RDONLY)) {
        if (!entry.isDirectory()) {
          char nameBuf[64] = "";
          entry.getName(nameBuf, sizeof(nameBuf));
          std::string fn = nameBuf;
          if (fn.size() > 4 && fn.rfind("._", 0) != 0 &&
              fn.substr(fn.size() - 4) == ".txt") {
            std::string body;
            size_t sz = entry.fileSize();
            if (sz > 0 && sz <= 32768) {
              body.resize(sz);
              int got = entry.read((uint8_t*)&body[0], sz);
              if (got > 0) body.resize((size_t)got);
              else body.clear();
            }
            noteList.push_back(parseNoteMeta(fn, body));
          }
        }
        entry.close();
        if (noteList.size() >= 40) break;
      }
      dir.close();
    }
  } else if (storageIsLittleFsReady()) {
    File dir = LittleFS.open(NOTES_DIR);
    if (dir && dir.isDirectory()) {
      File entry = dir.openNextFile();
      while (entry) {
        if (!entry.isDirectory()) {
          std::string fn = entry.name();
          size_t sl = fn.rfind('/');
          if (sl != std::string::npos) fn = fn.substr(sl + 1);
          if (fn.size() > 4 && fn.substr(fn.size() - 4) == ".txt") {
            std::string body;
            while (entry.available() && body.size() < 32768) body.push_back((char)entry.read());
            noteList.push_back(parseNoteMeta(fn, body));
          }
        }
        entry.close();
        entry = dir.openNextFile();
        if (noteList.size() >= 40) break;
      }
      dir.close();
    }
  }

  // Sort newest filename first (note_003 before note_001)
  std::sort(noteList.begin(), noteList.end(), [](const NoteMeta& a, const NoteMeta& b) {
    return a.filename > b.filename;
  });
  if (noteListSel >= (int)noteList.size()) noteListSel = noteList.empty() ? 0 : (int)noteList.size() - 1;
  if (noteListSel < 0) noteListSel = 0;
}

void notesBegin() {
  notesRefreshList();
}

int notesCount() {
  return (int)noteList.size();
}

bool notesCreateAndSave(const std::string& filename, const std::string& content) {
  bool ok = writeNoteFile(filename, content);
  if (ok) notesRefreshList();
  return ok;
}

static std::string nextNoteFilename() {
  int maxNum = 0;
  for (const auto& m : noteList) {
    if (m.filename.rfind("note_", 0) == 0) {
      int n = atoi(m.filename.c_str() + 5);
      if (n > maxNum) maxNum = n;
    }
  }
  char buf[32];
  snprintf(buf, sizeof(buf), "note_%03d.txt", maxNum + 1);
  return buf;
}

static void openNoteForEdit(const std::string& fname, bool isNew) {
  activeFile = fname;
  activeContent.clear();
  if (!isNew) readNoteFile(fname, activeContent);
  activeDirty = isNew;
  editScroll = 0;
  editIme.reset();
  gScreen = AppScreen::NOTES_EDIT;
  gScreenDirty = true;

  if (isNew) {
    // Prompt title / first line immediately so touch-only users can start typing right away!
    gTextInput.open("New Note (Title / Line 1)", "", false, [](const std::string& txt) {
      if (!txt.empty()) {
        activeContent = txt + "\n";
        activeDirty = true;
        writeNoteFile(activeFile, activeContent);
        activeDirty = false;
        setNoteToast("Saved");
      }
    });
  }
}

void notesOpenFile(const std::string& filename) {
  notesRefreshList();
  openNoteForEdit(filename, false);
}

static void saveActiveNote() {
  editIme.commit(activeContent);
  if (activeFile.empty()) activeFile = nextNoteFilename();
  if (writeNoteFile(activeFile, activeContent)) {
    activeDirty = false;
    setNoteToast("Saved to " + activeFile);
  } else {
    setNoteToast("Save failed!");
  }
}

void notesSaveAndClose() {
  editIme.commit(activeContent);
  if (!activeFile.empty() && (activeDirty || !activeContent.empty())) {
    if (!activeContent.empty()) {
      writeNoteFile(activeFile, activeContent);
    }
    activeDirty = false;
  }
  notesRefreshList();
  gScreen = AppScreen::NOTES_LIST;
  gScreenDirty = true;
}

// ===========================================================================
// NOTES LIST SCREEN
// ===========================================================================

void drawNotesListScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  char hdr[40];
  snprintf(hdr, sizeof(hdr), "Notes (%u)", (unsigned)noteList.size());
  uiDrawStatusBar(r, gpio, hdr);

  const int listTop = STATUS_BAR_H + 8;
  const int lineH = 44;
  int maxVis = (sh - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  if (noteListSel >= (int)noteList.size()) noteListSel = noteList.empty() ? 0 : (int)noteList.size() - 1;
  if (noteListSel < 0) noteListSel = 0;
  int startIdx = (noteListSel >= maxVis) ? (noteListSel - maxVis + 1) : 0;

  if (noteList.empty()) {
    uiText(r, FONT_UI, 16, listTop + 26, "No notes yet.", sw - 32, tc, EpdFontFamily::BOLD);
    uiText(r, FONT_SMALL, 16, listTop + 56, "Tap 'New' to write a note (Korean/English + Checklist).", sw - 32, tc);
    uiText(r, FONT_SMALL, 16, listTop + 80, "Saved to microSD: /prodigy/notes/*.txt", sw - 32, tc);
  } else {
    for (int i = 0; i < maxVis && (startIdx + i) < (int)noteList.size(); i++) {
      int idx = startIdx + i;
      int y = listTop + i * lineH;
      bool sel = (idx == noteListSel);
      const auto& nm = noteList[idx];

      if (sel) uiFillRect(r, 6, y, sw - 12, lineH - 4, tc);
      else r.drawRect(6, y, sw - 12, lineH - 4, tc);

      drawUtf8Mono(r, 12, y + 4, nm.title.c_str(), sw - 24, sel ? !tc : tc);

      char sub[64];
      snprintf(sub, sizeof(sub), "%s  |  %d lines  (%u B)",
               nm.filename.c_str(), nm.lineCount, (unsigned)nm.bytes);
      uiText(r, FONT_SMALL, 14, y + 24, sub, sw - 28, sel ? !tc : tc);
    }
  }

  uiDrawBottomBar(r, "New", "Open", deleteConfirm ? "DEL?" : "Delete", "Home");
}

void handleNotesListSwipe(bool up) {
  if (noteList.empty()) return;
  if (up) noteListSel = (noteListSel + 3 < (int)noteList.size()) ? (noteListSel + 3) : ((int)noteList.size() - 1);
  else noteListSel = (noteListSel >= 3) ? (noteListSel - 3) : 0;
  deleteConfirm = false;
  gScreenDirty = true;
}

void handleNotesListTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      deleteConfirm = false;
      openNoteForEdit(nextNoteFilename(), true);
    } else if (bar == 1) {
      deleteConfirm = false;
      if (!noteList.empty() && noteListSel >= 0 && noteListSel < (int)noteList.size()) {
        openNoteForEdit(noteList[noteListSel].filename, false);
      } else {
        openNoteForEdit(nextNoteFilename(), true);
      }
    } else if (bar == 2) {
      if (!noteList.empty() && noteListSel >= 0 && noteListSel < (int)noteList.size()) {
        if (!deleteConfirm) {
          deleteConfirm = true;
          gScreenDirty = true;
        } else {
          deleteNoteFile(noteList[noteListSel].filename);
          notesRefreshList();
          gScreenDirty = true;
        }
      }
    } else if (bar == 3) {
      deleteConfirm = false;
      gScreen = AppScreen::HOME;
      gScreenDirty = true;
    }
    return;
  }

  deleteConfirm = false;
  const int listTop = STATUS_BAR_H + 8;
  const int lineH = 44;
  int maxVis = (r.getScreenHeight() - listTop - BOTTOM_BAR_H - 4) / lineH;
  if (maxVis < 1) maxVis = 1;
  int startIdx = (noteListSel >= maxVis) ? (noteListSel - maxVis + 1) : 0;
  if (y >= listTop && y < r.getScreenHeight() - BOTTOM_BAR_H) {
    int row = (y - listTop) / lineH;
    if (row >= 0 && row < maxVis) {
      int idx = startIdx + row;
      if (idx >= 0 && idx < (int)noteList.size()) {
        if (idx == noteListSel) {
          openNoteForEdit(noteList[idx].filename, false);
        } else {
          noteListSel = idx;
          gScreenDirty = true;
        }
      }
    }
  }
}

void handleNotesListKey(const KeyEvent& ev) {
  if (!ev.pressed) return;
  if (ev.hidCode == HID_KEY_ESCAPE) { gScreen = AppScreen::HOME; gScreenDirty = true; }
  else if (ev.hidCode == HID_KEY_UP && !noteList.empty()) {
    noteListSel = (noteListSel + (int)noteList.size() - 1) % (int)noteList.size();
    deleteConfirm = false;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_DOWN && !noteList.empty()) {
    noteListSel = (noteListSel + 1) % (int)noteList.size();
    deleteConfirm = false;
    gScreenDirty = true;
  } else if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    if (!noteList.empty()) openNoteForEdit(noteList[noteListSel].filename, false);
    else openNoteForEdit(nextNoteFilename(), true);
  } else if (ev.ascii == 'n' || ev.ascii == 'N') {
    openNoteForEdit(nextNoteFilename(), true);
  }
}

// ===========================================================================
// NOTES EDITOR SCREEN (Korean/English + Checklist + BLE KB + OSK)
// ===========================================================================

struct NoteVisLine {
  std::string text;
  int logicalLineIdx = 0;  // 0-based line in activeContent (for checklist toggle!)
  bool isFirstSegment = false;
};

static size_t utf8Len(unsigned char b) {
  if (b < 0x80) return 1;
  if ((b & 0xE0) == 0xC0) return 2;
  if ((b & 0xF0) == 0xE0) return 3;
  if ((b & 0xF8) == 0xF0) return 4;
  return 1;
}

static void buildNoteVisualLines(const std::string& fullText, int maxPx, std::vector<NoteVisLine>& out) {
  out.clear();
  int logIdx = 0;
  size_t pos = 0;
  while (pos <= fullText.size()) {
    size_t nl = fullText.find('\n', pos);
    std::string para = (nl == std::string::npos) ? fullText.substr(pos) : fullText.substr(pos, nl - pos);
    if (!para.empty() && para.back() == '\r') para.pop_back();

    if (para.empty()) {
      out.push_back({"", logIdx, true});
    } else {
      std::string cur;
      int px = 0;
      bool firstSeg = true;
      size_t i = 0;
      while (i < para.size()) {
        size_t cl = utf8Len((unsigned char)para[i]);
        if (i + cl > para.size()) cl = para.size() - i;
        int cw = (cl == 1) ? 8 : 16;
        if (px + cw > maxPx && !cur.empty()) {
          out.push_back({cur, logIdx, firstSeg});
          cur.clear();
          px = 0;
          firstSeg = false;
        }
        cur.append(para, i, cl);
        px += cw;
        i += cl;
      }
      out.push_back({cur, logIdx, firstSeg});
    }

    if (nl == std::string::npos) break;
    pos = nl + 1;
    logIdx++;
  }
}

// Toggle "[ ] " <-> "[x] " at logical line index
static bool toggleChecklistAtLine(int targetLine) {
  int curLine = 0;
  size_t pos = 0;
  while (pos < activeContent.size()) {
    if (curLine == targetLine) {
      if (activeContent.compare(pos, 3, "[ ]") == 0) {
        activeContent[pos + 1] = 'x';
        activeDirty = true;
        return true;
      }
      if (activeContent.compare(pos, 3, "[x]") == 0 || activeContent.compare(pos, 3, "[X]") == 0) {
        activeContent[pos + 1] = ' ';
        activeDirty = true;
        return true;
      }
      return false;
    }
    size_t nl = activeContent.find('\n', pos);
    if (nl == std::string::npos) break;
    pos = nl + 1;
    curLine++;
  }
  return false;
}

static std::vector<NoteVisLine> cachedVisLines;
static int cachedStartVis = 0;

void drawNotesEditScreen(GfxRenderer& r, HalGPIO& gpio) {
  const int sw = r.getScreenWidth();
  const int sh = r.getScreenHeight();
  const bool tc = !gConfig.darkMode;

  r.clearScreen();
  if (gConfig.darkMode) uiFillRect(r, 0, 0, sw, sh, true);

  char hdr[48];
  snprintf(hdr, sizeof(hdr), "%s%s [%s]",
           activeFile.c_str(), activeDirty ? "*" : "",
           editKoreanMode ? "KR" : "EN");
  uiDrawStatusBar(r, gpio, hdr);

  const int topY = STATUS_BAR_H + 6;
  const int infoH = 22;
  const int areaH = sh - topY - BOTTOM_BAR_H - infoH - 4;
  const int lineH = 21;
  const int maxRows = (areaH > lineH) ? (areaH / lineH) : 1;
  const int maxPx = sw - 16;

  std::string displayStr = activeContent + editIme.composingUtf8() + "_";
  buildNoteVisualLines(displayStr, maxPx, cachedVisLines);

  int total = (int)cachedVisLines.size();
  int maxScroll = (total > maxRows) ? (total - maxRows) : 0;
  if (editScroll > maxScroll) editScroll = maxScroll;
  if (editScroll < 0) editScroll = 0;

  int endIdx = total - editScroll;
  int startIdx = endIdx - maxRows;
  if (startIdx < 0) startIdx = 0;
  cachedStartVis = startIdx;

  for (int row = 0; row < maxRows && (startIdx + row) < endIdx; row++) {
    const auto& vl = cachedVisLines[startIdx + row];
    int y = topY + row * lineH;
    // Draw checkbox graphic cleanly for "[ ]" / "[x]" lines
    if (vl.isFirstSegment && vl.text.size() >= 3 &&
        (vl.text.rfind("[ ]", 0) == 0 || vl.text.rfind("[x]", 0) == 0 || vl.text.rfind("[X]", 0) == 0)) {
      bool checked = (vl.text[1] == 'x' || vl.text[1] == 'X');
      r.drawRect(8, y + 2, 14, 14, tc);
      if (checked) {
        uiFillRect(r, 11, y + 5, 8, 8, tc);
      }
      const char* rest = vl.text.c_str() + 3;
      if (*rest == ' ') rest++;
      drawUtf8Mono(r, 28, y + 1, rest, maxPx - 20, tc);
    } else {
      drawUtf8Mono(r, 8, y + 1, vl.text.c_str(), maxPx, tc);
    }
  }

  // Footer hint / toast bar
  int iy = sh - BOTTOM_BAR_H - infoH;
  r.drawLine(0, iy, sw - 1, iy, tc);
  std::string hint;
  if (noteToastUntilMs > millis() && !noteToast.empty()) {
    hint = "* " + noteToast;
  } else {
    hint = "BLE KB: type directly (Ctrl+Space=KR/EN, Ctrl+S=Save) | Tap [ ] to check";
  }
  uiText(r, FONT_SMALL, 8, iy + 4, hint.c_str(), sw - 16, tc);

  uiDrawBottomBar(r, "+Line", "+Todo", "Save", "Back");
}

void handleNotesEditSwipe(bool up) {
  if (up) editScroll = (editScroll > 6) ? (editScroll - 6) : 0;
  else editScroll += 6;
  gScreenDirty = true;
}

void handleNotesEditTap(GfxRenderer& r, int x, int y) {
  int bar = uiHitBottomBar(r, x, y);
  if (bar >= 0) {
    if (bar == 0) {
      editIme.commit(activeContent);
      gTextInput.open("Add Note Line", "", false, [](const std::string& txt) {
        if (!txt.empty()) {
          if (!activeContent.empty() && activeContent.back() != '\n') activeContent.push_back('\n');
          activeContent += txt + "\n";
          activeDirty = true;
          editScroll = 0;
        }
      });
    } else if (bar == 1) {
      editIme.commit(activeContent);
      gTextInput.open("Add Checklist Item", "", false, [](const std::string& txt) {
        if (!txt.empty()) {
          if (!activeContent.empty() && activeContent.back() != '\n') activeContent.push_back('\n');
          activeContent += "[ ] " + txt + "\n";
          activeDirty = true;
          editScroll = 0;
        }
      });
    } else if (bar == 2) {
      saveActiveNote();
    } else if (bar == 3) {
      notesSaveAndClose();
    }
    return;
  }

  // Check if user tapped a checklist row to toggle [ ] <-> [x]
  const int topY = STATUS_BAR_H + 6;
  const int lineH = 21;
  int maxRows = (r.getScreenHeight() - BOTTOM_BAR_H - 22 - topY) / lineH;
  if (maxRows < 1) maxRows = 1;
  if (y >= topY && y < r.getScreenHeight() - BOTTOM_BAR_H - 22) {
    int row = (y - topY) / lineH;
    if (row >= 0 && row < maxRows) {
      int visIdx = cachedStartVis + row;
      if (visIdx >= 0 && visIdx < (int)cachedVisLines.size()) {
        if (toggleChecklistAtLine(cachedVisLines[visIdx].logicalLineIdx)) {
          gScreenDirty = true;
          return;
        }
      }
    }
    // Otherwise tap top/bottom to scroll
    int midY = (topY + (r.getScreenHeight() - BOTTOM_BAR_H - 22)) / 2;
    if (y < midY) editScroll += 6;
    else editScroll = (editScroll > 6) ? (editScroll - 6) : 0;
    gScreenDirty = true;
  }
}

void handleNotesEditKey(const KeyEvent& ev) {
  if (!ev.pressed) return;

  // Toggle Korean/English with Ctrl+Space (modifiers bit 0 or 4 = Ctrl, or Shift+Space bit 1 or 5)
  bool ctrl = (ev.modifiers & 0x11) != 0;
  bool shift = (ev.modifiers & 0x22) != 0;
  if ((ctrl || shift) && ev.hidCode == HID_KEY_SPACE) {
    editIme.commit(activeContent);
    editKoreanMode = !editKoreanMode;
    setNoteToast(editKoreanMode ? "Korean (2-beolsik)" : "English");
    return;
  }
  // Ctrl+S -> Save
  if (ctrl && (ev.hidCode == (HID_KEY_A + ('s' - 'a')) || ev.ascii == 0x13)) {
    saveActiveNote();
    return;
  }
  if (ev.hidCode == HID_KEY_ESCAPE) {
    notesSaveAndClose();
    return;
  }
  if (ev.hidCode == HID_KEY_PGUP || ev.hidCode == HID_KEY_UP) {
    editScroll += 6;
    gScreenDirty = true;
    return;
  }
  if (ev.hidCode == HID_KEY_PGDN || ev.hidCode == HID_KEY_DOWN) {
    editScroll = (editScroll > 6) ? (editScroll - 6) : 0;
    gScreenDirty = true;
    return;
  }
  if (ev.hidCode == HID_KEY_BACKSPACE || ev.ascii == '\b' || ev.ascii == 0x7F) {
    editIme.backspace(activeContent);
    activeDirty = true;
    gScreenDirty = true;
    return;
  }
  if (ev.hidCode == HID_KEY_ENTER || ev.ascii == '\n' || ev.ascii == '\r') {
    editIme.commit(activeContent);
    activeContent.push_back('\n');
    activeDirty = true;
    editScroll = 0;
    gScreenDirty = true;
    return;
  }
  if (ev.ascii >= 0x20 && ev.ascii <= 0x7E) {
    if (editKoreanMode) {
      if (!editIme.feedAscii(ev.ascii, activeContent)) {
        activeContent.push_back(ev.ascii);
      }
    } else {
      activeContent.push_back(ev.ascii);
    }
    activeDirty = true;
    editScroll = 0;
    gScreenDirty = true;
  }
}
