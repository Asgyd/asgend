/* Bitmap font of the offscreen renderer (generated: font_data.c). */
#ifndef ASGEND_UI_RENDER_FONT_H
#define ASGEND_UI_RENDER_FONT_H

typedef struct {
    unsigned codepoint;
    const char *regular;   /* CELL_W*CELL_H 4-bit coverage, two pixels per byte, rows top to bottom */
    const char *bold;
} UiGlyph;

extern const int UI_FONT_CELL_W;
extern const int UI_FONT_CELL_H;
extern const unsigned UI_FONT_GLYPH_COUNT;
extern const UiGlyph UI_FONT_GLYPHS[];   /* sorted by codepoint */

#endif
