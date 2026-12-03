#pragma once

#include <cstdint>
#include <string>

// Standard Korean 2-beolsik (두벌식) Hangul syllable compositor.
// Composes QWERTY ASCII keys into UTF-8 Hangul Jamo & Syllables directly.
class HangulIme {
 public:
  void reset();
  bool hasComposition() const { return cho >= 0 || jung >= 0; }

  // Flush any in-progress syllable into `out` and clear state.
  void commit(std::string& out);

  // Feed a QWERTY ASCII key (e.g. 'd', 'k', 's', 'Q', ...).
  // Returns true if handled as Hangul Jamo; if false, commits composition first.
  bool feedAscii(char c, std::string& out);

  // Backspace: decomposes in-progress syllable step-by-step, or deletes 1 UTF-8
  // codepoint from `out` if no active composition.
  void backspace(std::string& out);

  // Return UTF-8 string of the currently composing glyph (empty if none).
  std::string composingUtf8() const;

  // Helper: pop one full UTF-8 codepoint from the end of a string.
  static void popUtf8Char(std::string& s);

  // Helper: append Unicode codepoint as UTF-8.
  static void appendUtf8(std::string& s, uint32_t cp);

 private:
  int cho = -1;   // 0..18
  int jung = -1;  // 0..20
  int jong = 0;   // 0..27 (0 = none)

  uint32_t currentCodepoint() const;
  void flushCurrent(std::string& out);
};
