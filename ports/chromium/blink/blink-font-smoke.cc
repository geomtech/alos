#include <setjmp.h>
#include <stdio.h>

#include "skia/ext/font_utils.h"
#include "third_party/skia/include/core/SkFont.h"
#include "third_party/skia/include/core/SkTypeface.h"

int main() {
  jmp_buf env;
  switch (setjmp(env)) {
    case 0:
      longjmp(env, 42);
    case 42:
      break;
    default:
      fputs("blink-font-smoke: incorrect longjmp return value\n", stderr);
      return 1;
  }

  const SkFont font = skia::DefaultFont();
  if (font.unicharToGlyph('A') == 0 || font.unicharToGlyph(0x00e9) == 0) {
    fputs("blink-font-smoke: missing glyphs in the default font\n", stderr);
    return 1;
  }
  puts("blink-font-smoke: PASS");
  return 0;
}
