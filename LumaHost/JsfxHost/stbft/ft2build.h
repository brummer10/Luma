
/*
 * ft2build.h - the part of FreeType which SWELL uses, done with stb_truetype
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

/****************************************************************
    Stands in for FreeType when swell-gdi-lice.cpp is built with
    SWELL_FREETYPE, so it needs no change and nothing links to
    libfreetype. Only what that file uses is here: keep this
    folder out of the include path of anything else.

    Everything is static on purpose: cairo brings the real
    libfreetype into the process, no symbol of it may be replaced.
****************************************************************/

#pragma once

// swell.h comes first and defines min and max as macros
#pragma push_macro("min")
#pragma push_macro("max")
#undef min
#undef max

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../../../libxputty/xputty/header/stb_truetype.h"

// swell includes these after ft2build.h, there is nothing left to declare
#define FT_FREETYPE_H <stddef.h>
#define FT_GLYPH_H <stddef.h>

#define FT_LOAD_DEFAULT 0
#define FT_LOAD_RENDER 4
#define FT_PIXEL_MODE_MONO 1
#define FT_PIXEL_MODE_GRAY 2

// sizes of 26.6 fixed point, like FreeType
struct FT_Size_Metrics { long ascender, descender, height; };
struct FT_SizeRec_ { FT_Size_Metrics metrics; };
struct FT_Glyph_Metrics { long width, horiBearingX, horiAdvance; };
struct FT_Bitmap { unsigned int rows, width; int pitch; unsigned char* buffer; unsigned char pixel_mode; };
struct FT_GlyphSlotRec_ { FT_Glyph_Metrics metrics; FT_Bitmap bitmap; int bitmap_left, bitmap_top; };
typedef FT_GlyphSlotRec_* FT_GlyphSlot;

struct FT_FaceRec_ {
    char* family_name;
    FT_SizeRec_* size;
    FT_GlyphSlot glyph;
    // not part of FreeType
    stbtt_fontinfo info;
    float sx, sy;
    int refs;
    FT_SizeRec_ size_rec;
    FT_GlyphSlotRec_ slot;
    std::vector<unsigned char> pixels;
    std::string family;
};
typedef FT_FaceRec_ FT_FaceRec;
typedef FT_FaceRec_* FT_Face;
typedef int* FT_Library;

static int FT_Init_FreeType(FT_Library* lib) {
    static int the_library;
    *lib = &the_library;
    return 0;
}

// the files are read once, the faces of all sizes share them
static const std::vector<unsigned char>* stbft_file(const char* path) {
    static std::map<std::string, std::vector<unsigned char>> files;
    auto it = files.find(path);
    if (it != files.end()) return &it->second;
    FILE* f = fopen(path, "rb");
    if (!f) return nullptr;
    std::vector<unsigned char> data;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size > 12 && size < 64 * 1024 * 1024) {
        data.resize((size_t)size);
        if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
    }
    fclose(f);
    if (data.empty()) return nullptr;
    return &files.emplace(path, std::move(data)).first->second;
}

static int FT_Set_Char_Size(FT_Face face, long width, long height, unsigned, unsigned) {
    float w = width / 64.0f, h = height / 64.0f;       // pixels per em at 72 dpi
    if (h <= 0) h = w > 0 ? w : 12;
    if (w <= 0) w = h;
    face->sy = stbtt_ScaleForMappingEmToPixels(&face->info, h);
    face->sx = stbtt_ScaleForMappingEmToPixels(&face->info, w);
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(&face->info, &ascent, &descent, &gap);
    FT_Size_Metrics& m = face->size_rec.metrics;
    m.ascender = (long)ceilf(ascent * face->sy) * 64;
    m.descender = (long)floorf(descent * face->sy) * 64;
    m.height = lroundf((ascent - descent + gap) * face->sy) * 64;
    return 0;
}

static int FT_New_Face(FT_Library, const char* path, long index, FT_Face* out) {
    const std::vector<unsigned char>* data = stbft_file(path);
    if (!data) return 1;
    const int offset = stbtt_GetFontOffsetForIndex(data->data(), (int)index);
    if (offset < 0) return 1;
    FT_Face face = new FT_FaceRec_();
    if (!stbtt_InitFont(&face->info, data->data(), offset)) { delete face; return 1; }
    // the family name is UTF-16, only its ASCII part is taken
    int len = 0;
    const char* name = stbtt_GetFontNameString(&face->info, &len, STBTT_PLATFORM_ID_MICROSOFT,
            STBTT_MS_EID_UNICODE_BMP, STBTT_MS_LANG_ENGLISH, 1);
    for (int i = 0; name && i + 1 < len; i += 2)
        if (!name[i] && name[i + 1] > 0) face->family += name[i + 1];
    face->family_name = &face->family[0];
    face->size = &face->size_rec;
    face->glyph = &face->slot;
    face->refs = 1;
    FT_Set_Char_Size(face, 0, 12 * 64, 0, 0);
    *out = face;
    return 0;
}

static int FT_Reference_Face(FT_Face face) {
    if (face) ++face->refs;
    return 0;
}

static int FT_Done_Face(FT_Face face) {
    if (face && --face->refs <= 0) delete face;
    return 0;
}

static int FT_Get_Char_Index(FT_Face face, unsigned long c) {
    return face ? stbtt_FindGlyphIndex(&face->info, (int)c) : 0;
}

// a character the font has not gets its "missing" glyph, as with FreeType
static int FT_Load_Char(FT_Face face, unsigned long c, int flags) {
    if (!face) return 1;
    const int glyph = stbtt_FindGlyphIndex(&face->info, (int)c);
    int advance = 0, bearing = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphHMetrics(&face->info, glyph, &advance, &bearing);
    stbtt_GetGlyphBitmapBox(&face->info, glyph, face->sx, face->sy, &x0, &y0, &x1, &y1);
    FT_GlyphSlotRec_& g = face->slot;
    g.metrics.width = (x1 - x0) * 64;
    g.metrics.horiBearingX = x0 * 64;
    g.metrics.horiAdvance = lroundf(advance * face->sx) * 64;   // whole pixels
    g.bitmap = FT_Bitmap();
    g.bitmap.pixel_mode = FT_PIXEL_MODE_GRAY;
    g.bitmap_left = x0;
    g.bitmap_top = -y0;
    const int w = x1 - x0, h = y1 - y0;
    if ((flags & FT_LOAD_RENDER) && w > 0 && h > 0 && w < 4096 && h < 4096) {
        face->pixels.assign((size_t)w * h, 0);
        stbtt_MakeGlyphBitmap(&face->info, face->pixels.data(), w, h, w, face->sx, face->sy, glyph);
        g.bitmap.width = w;
        g.bitmap.rows = h;
        g.bitmap.pitch = w;
        g.bitmap.buffer = face->pixels.data();
    }
    return 0;
}

#pragma pop_macro("max")
#pragma pop_macro("min")
