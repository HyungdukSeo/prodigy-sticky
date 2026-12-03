#include "hangul_ime.h"

// Choseong (0..18) compatibility Jamo codepoints
static const uint16_t CHO_JAMO[19] = {
  0x3131, 0x3132, 0x3134, 0x3137, 0x3138, 0x3139, 0x3141, 0x3142, 0x3143,
  0x3145, 0x3146, 0x3147, 0x3148, 0x3149, 0x314A, 0x314B, 0x314C, 0x314D, 0x314E
};
// Jungseong (0..20) compatibility Jamo codepoints: 0x314F + jung

// Map single consonant (choseong index 0..18) to jongseong index (0 if not valid as jongseong)
static const uint8_t CHO_TO_JONG[19] = {
  1,  // ㄱ
  2,  // ㄲ
  4,  // ㄴ
  7,  // ㄷ
  0,  // ㄸ (none)
  8,  // ㄹ
  16, // ㅁ
  17, // ㅂ
  0,  // ㅃ (none)
  19, // ㅅ
  20, // ㅆ
  21, // ㅇ
  22, // ㅈ
  0,  // ㅉ (none)
  23, // ㅊ
  24, // ㅋ
  25, // ㅌ
  26, // ㅍ
  27  // ㅎ
};

// Map single jongseong (1..27) back to choseong index (0..18), or -1 if compound
static int jongToSingleCho(int j) {
  for (int i = 0; i < 19; i++) {
    if (CHO_TO_JONG[i] == j && j != 0) return i;
  }
  return -1;
}

// Combine two vowels into a compound vowel (returns 0..20 or -1)
static int combineJung(int a, int b) {
  if (a == 8 && b == 0)  return 9;   // ㅗ + ㅏ = ㅘ
  if (a == 8 && b == 1)  return 10;  // ㅗ + ㅐ = ㅙ
  if (a == 8 && b == 20) return 11;  // ㅗ + ㅣ = ㅚ
  if (a == 13 && b == 4) return 14;  // ㅜ + ㅓ = ㅝ
  if (a == 13 && b == 5) return 15;  // ㅜ + ㅔ = ㅞ
  if (a == 13 && b == 20)return 16;  // ㅜ + ㅣ = ㅟ
  if (a == 18 && b == 20)return 19;  // ㅡ + ㅣ = ㅢ
  return -1;
}

// Split compound vowel back to first vowel on backspace (returns base or -1)
static int splitJungBase(int j) {
  switch (j) {
    case 9: case 10: case 11: return 8;   // ㅘ ㅙ ㅚ -> ㅗ
    case 14: case 15: case 16: return 13; // ㅝ ㅞ ㅟ -> ㅜ
    case 19: return 18;                   // ㅢ -> ㅡ
    default: return -1;
  }
}

// Combine existing jongseong + next consonant (choIdx) into compound jongseong (0 if none)
static int combineJong(int j, int nextCho) {
  if (j == 1 && nextCho == 9) return 3;   // ㄱ + ㅅ = ㄳ
  if (j == 4 && nextCho == 12) return 5;  // ㄴ + ㅈ = ㄵ
  if (j == 4 && nextCho == 18) return 6;  // ㄴ + ㅎ = ㄶ
  if (j == 8 && nextCho == 0) return 9;   // ㄹ + ㄱ = ㄺ
  if (j == 8 && nextCho == 6) return 10;  // ㄹ + ㅁ = ㄻ
  if (j == 8 && nextCho == 7) return 11;  // ㄹ + ㅂ = ㄼ
  if (j == 8 && nextCho == 9) return 12;  // ㄹ + ㅅ = ㄽ
  if (j == 8 && nextCho == 16) return 13; // ㄹ + ㅌ = ㄾ
  if (j == 8 && nextCho == 17) return 14; // ㄹ + ㅍ = ㄿ
  if (j == 8 && nextCho == 18) return 15; // ㄹ + ㅎ = ㅀ
  if (j == 17 && nextCho == 9) return 18; // ㅂ + ㅅ = ㅄ
  return 0;
}

// Split compound jongseong into (firstJong, secondCho). Returns false if single.
static bool splitCompoundJong(int j, int& firstJong, int& secondCho) {
  switch (j) {
    case 3:  firstJong = 1;  secondCho = 9;  return true;  // ㄳ
    case 5:  firstJong = 4;  secondCho = 12; return true;  // ㄵ
    case 6:  firstJong = 4;  secondCho = 18; return true;  // ㄶ
    case 9:  firstJong = 8;  secondCho = 0;  return true;  // ㄺ
    case 10: firstJong = 8;  secondCho = 6;  return true;  // ㄻ
    case 11: firstJong = 8;  secondCho = 7;  return true;  // ㄼ
    case 12: firstJong = 8;  secondCho = 9;  return true;  // ㄽ
    case 13: firstJong = 8;  secondCho = 16; return true;  // ㄾ
    case 14: firstJong = 8;  secondCho = 17; return true;  // ㄿ
    case 15: firstJong = 8;  secondCho = 18; return true;  // ㅀ
    case 18: firstJong = 17; secondCho = 9;  return true;  // ㅄ
    default: return false;
  }
}

// Map QWERTY ASCII -> consonant (choIdx >= 0, isVowel=false) or vowel (jungIdx >= 0, isVowel=true)
static bool mapQwertyToJamo(char c, bool& isVowel, int& idx) {
  switch (c) {
    // Consonants (Choseong 0..18)
    case 'r': isVowel = false; idx = 0;  return true; // ㄱ
    case 'R': isVowel = false; idx = 1;  return true; // ㄲ
    case 's': case 'S': isVowel = false; idx = 2;  return true; // ㄴ
    case 'e': isVowel = false; idx = 3;  return true; // ㄷ
    case 'E': isVowel = false; idx = 4;  return true; // ㄸ
    case 'f': case 'F': isVowel = false; idx = 5;  return true; // ㄹ
    case 'a': case 'A': isVowel = false; idx = 6;  return true; // ㅁ
    case 'q': isVowel = false; idx = 7;  return true; // ㅂ
    case 'Q': isVowel = false; idx = 8;  return true; // ㅃ
    case 't': isVowel = false; idx = 9;  return true; // ㅅ
    case 'T': isVowel = false; idx = 10; return true; // ㅆ
    case 'd': case 'D': isVowel = false; idx = 11; return true; // ㅇ
    case 'w': isVowel = false; idx = 12; return true; // ㅈ
    case 'W': isVowel = false; idx = 13; return true; // ㅉ
    case 'c': case 'C': isVowel = false; idx = 14; return true; // ㅊ
    case 'z': case 'Z': isVowel = false; idx = 15; return true; // ㅋ
    case 'x': case 'X': isVowel = false; idx = 16; return true; // ㅌ
    case 'v': case 'V': isVowel = false; idx = 17; return true; // ㅍ
    case 'g': case 'G': isVowel = false; idx = 18; return true; // ㅎ

    // Vowels (Jungseong 0..20)
    case 'k': case 'K': isVowel = true; idx = 0;  return true; // ㅏ
    case 'o': isVowel = true; idx = 1;  return true; // ㅐ
    case 'i': case 'I': isVowel = true; idx = 2;  return true; // ㅑ
    case 'O': isVowel = true; idx = 3;  return true; // ㅒ
    case 'j': case 'J': isVowel = true; idx = 4;  return true; // ㅓ
    case 'p': isVowel = true; idx = 5;  return true; // ㅔ
    case 'u': case 'U': isVowel = true; idx = 6;  return true; // ㅕ
    case 'P': isVowel = true; idx = 7;  return true; // ㅖ
    case 'h': case 'H': isVowel = true; idx = 8;  return true; // ㅗ
    case 'y': case 'Y': isVowel = true; idx = 12; return true; // ㅛ
    case 'n': case 'N': isVowel = true; idx = 13; return true; // ㅜ
    case 'b': case 'B': isVowel = true; idx = 17; return true; // ㅠ
    case 'm': case 'M': isVowel = true; idx = 18; return true; // ㅡ
    case 'l': case 'L': isVowel = true; idx = 20; return true; // ㅣ
    default: return false;
  }
}

void HangulIme::appendUtf8(std::string& s, uint32_t cp) {
  if (cp == 0) return;
  if (cp < 0x80) {
    s.push_back((char)cp);
  } else if (cp < 0x800) {
    s.push_back((char)(0xC0 | (cp >> 6)));
    s.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    s.push_back((char)(0xE0 | (cp >> 12)));
    s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    s.push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    s.push_back((char)(0xF0 | (cp >> 18)));
    s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    s.push_back((char)(0x80 | (cp & 0x3F)));
  }
}

void HangulIme::popUtf8Char(std::string& s) {
  if (s.empty()) return;
  while (!s.empty() && (((unsigned char)s.back() & 0xC0) == 0x80)) {
    s.pop_back();
  }
  if (!s.empty()) s.pop_back();
}

void HangulIme::reset() {
  cho = -1;
  jung = -1;
  jong = 0;
}

uint32_t HangulIme::currentCodepoint() const {
  if (cho >= 0 && jung >= 0) {
    return 0xAC00u + (uint32_t)(cho * 21 * 28 + jung * 28 + jong);
  }
  if (cho >= 0) return CHO_JAMO[cho];
  if (jung >= 0) return 0x314Fu + (uint32_t)jung;
  return 0;
}

std::string HangulIme::composingUtf8() const {
  std::string r;
  uint32_t cp = currentCodepoint();
  if (cp) appendUtf8(r, cp);
  return r;
}

void HangulIme::flushCurrent(std::string& out) {
  uint32_t cp = currentCodepoint();
  if (cp) appendUtf8(out, cp);
  reset();
}

void HangulIme::commit(std::string& out) {
  flushCurrent(out);
}

bool HangulIme::feedAscii(char c, std::string& out) {
  bool isVowel = false;
  int idx = -1;
  if (!mapQwertyToJamo(c, isVowel, idx)) {
    flushCurrent(out);
    return false;
  }

  if (!isVowel) {
    // Incoming consonant
    if (cho < 0 && jung < 0) {
      cho = idx;
    } else if (cho >= 0 && jung < 0) {
      // Previous lone consonant -> flush it and start new
      flushCurrent(out);
      cho = idx;
    } else if (cho < 0 && jung >= 0) {
      // Previous lone vowel -> flush it and start new consonant
      flushCurrent(out);
      cho = idx;
    } else if (jong == 0) {
      // Have cho + jung, try placing as jongseong
      int j = CHO_TO_JONG[idx];
      if (j != 0) {
        jong = j;
      } else {
        flushCurrent(out);
        cho = idx;
      }
    } else {
      // Have cho + jung + jong, try compound jongseong
      int comp = combineJong(jong, idx);
      if (comp != 0) {
        jong = comp;
      } else {
        flushCurrent(out);
        cho = idx;
      }
    }
  } else {
    // Incoming vowel
    if (cho < 0 && jung < 0) {
      jung = idx;
    } else if (cho >= 0 && jung < 0) {
      jung = idx;
    } else if (jong == 0) {
      // Try combining vowels (e.g. ㅗ + ㅏ = ㅘ)
      int comp = combineJung(jung, idx);
      if (comp >= 0) {
        jung = comp;
      } else {
        flushCurrent(out);
        jung = idx;
      }
    } else {
      // Have jongseong and vowel arrives -> move trailing consonant to next syllable!
      int firstJong = 0, secondCho = -1;
      if (splitCompoundJong(jong, firstJong, secondCho)) {
        jong = firstJong;
        flushCurrent(out);
        cho = secondCho;
        jung = idx;
      } else {
        int nextCho = jongToSingleCho(jong);
        jong = 0;
        flushCurrent(out);
        cho = nextCho;
        jung = idx;
      }
    }
  }
  return true;
}

void HangulIme::backspace(std::string& out) {
  if (!hasComposition()) {
    popUtf8Char(out);
    return;
  }
  if (jong != 0) {
    int firstJong = 0, secondCho = -1;
    if (splitCompoundJong(jong, firstJong, secondCho)) {
      jong = firstJong;
    } else {
      jong = 0;
    }
  } else if (jung >= 0) {
    int base = splitJungBase(jung);
    if (base >= 0) jung = base;
    else jung = -1;
  } else if (cho >= 0) {
    cho = -1;
  }
}
