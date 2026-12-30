// Issue #1000: a text size of 0 must not make later font measurements divide
// by zero. Runs the pinned HarfBuzz and minikin's extentFontMetrics, as
// tools/test_text_zero_scale.py extracts it from FontCollection.cpp, on real
// fonts. The font chain is the one Font::prepareFont and getAdjustedFont
// build: an upem-scaled parent with the OpenType functions, the shared base
// sub-font, and a cached variation sub-font of the base (wght 700).
//
//   zero_scale_test <font> <variable-font> check              every contract; exit 0
//   zero_scale_test <font> <variable-font> backstop           HarfBuzz alone, parent scale 0
//   zero_scale_test <font> <variable-font> sequence-original  size 0, then a sub-font
//                                                             measurement, unpatched minikin
//   zero_scale_test <font> <variable-font> sequence-patched   the same with patched minikin
//
// backstop and sequence-original are the crash paths: with unpatched HarfBuzz
// they die of SIGFPE on x86-64. sequence-patched must not, whichever HarfBuzz.
//
// minikin only takes the extents that hb_ot_layout_get_font_extents2 finds in
// a BASE table, and neither font has one: with the real fonts alone, both
// versions measure 0 at every size. So the comparisons with the unpatched code
// serve each face a small BASE table for hebr over its own tables. The crash
// paths keep the real font, since #1000 crashed in HarfBuzz's fallback for a
// font without BASE.
#include <hb-ot.h>
#include <hb.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "extent_host.h"

namespace {

using minikin::HbFontUniquePtr;

int failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

// BASE 1.0, one axis for horizontal and vertical text: hebr's default MinMax
// is min -301, max 901 font units.
const unsigned char kBase[] = {
    0, 1, 0, 0, 0, 8, 0, 8,          // version 1.0, horizAxis, vertAxis
    0, 0, 0, 4,                      // Axis: no tag list, script list
    0, 1, 'h', 'e', 'b', 'r', 0, 8,  // BaseScriptList: hebr
    0, 0, 0, 6, 0, 0,                // BaseScript: default MinMax
    0, 6, 0, 10, 0, 0,               // MinMax: min, max
    0, 1, 0xFE, 0xD3,                // min: format 1, -301
    0, 1, 0x03, 0x85,                // max: format 1, 901
};

// BASE 1.1 for the variable font, the same values with a Device table on each
// coordinate: min moves by +1 px at 14 ppem only (hinting, which reads the
// ppem), max by +99 units at wght 700 (an ItemVariationStore, which reads the
// variation coordinates).
const unsigned char kVariableBase[] = {
    0, 1, 0, 1, 0, 12, 0, 12, 0, 0, 0, 62,     // version 1.1, axes, variation store
    0, 0, 0, 4,                                // 12 Axis
    0, 1, 'h', 'e', 'b', 'r', 0, 8,            // 16 BaseScriptList
    0, 0, 0, 6, 0, 0,                          // 24 BaseScript
    0, 6, 0, 20, 0, 0,                         // 30 MinMax: min at 36, max at 50
    0, 3, 0xFE, 0xD3, 0, 6,                    // 36 min: format 3, -301, device
    0, 14, 0, 14, 0, 1, 0x40, 0x00,            // 42 hinting device: +1 at 14 ppem
    0, 3, 0x03, 0x85, 0, 6,                    // 50 max: format 3, 901, device
    0, 0, 0, 0, 0x80, 0x00,                    // 56 VariationIndex 0/0
    0, 1, 0, 0, 0, 12, 0, 1, 0, 0, 0, 22,      // 62 ItemVariationStore
    0, 1, 0, 1, 0, 0, 0x40, 0x00, 0x40, 0x00,  // 74 one region: wght peak at 1.0
    0, 1, 0, 0, 0, 1, 0, 0, 99,                // 84 one item: +99 in that region
};

struct Tables {
    hb_face_t* source;
    hb_blob_t* base;
};

hb_blob_t* referenceTable(hb_face_t*, hb_tag_t tag, void* data) {
    const Tables* tables = static_cast<const Tables*>(data);
    if (tag == HB_TAG('B', 'A', 'S', 'E')) return hb_blob_reference(tables->base);
    return hb_face_reference_table(tables->source, tag);
}

void destroyTables(void* data) {
    Tables* tables = static_cast<Tables*>(data);
    hb_blob_destroy(tables->base);
    hb_face_destroy(tables->source);
    delete tables;
}

// source, with table served as its BASE and every other table forwarded.
hb_face_t* withBase(hb_face_t* source, const unsigned char* table, unsigned length) {
    Tables* tables = new Tables{hb_face_reference(source),
                                hb_blob_create(reinterpret_cast<const char*>(table), length,
                                               HB_MEMORY_MODE_READONLY, nullptr, nullptr)};
    hb_face_t* face = hb_face_create_for_tables(referenceTable, tables, destroyTables);
    hb_face_set_upem(face, hb_face_get_upem(source));
    return face;
}

struct Chain {
    HbFontUniquePtr parent;
    HbFontUniquePtr base;
    HbFontUniquePtr variation;
    unsigned upem = 0;
};

Chain makeChain(hb_face_t* face) {
    Chain chain;
    chain.parent.reset(hb_font_create(face));
    hb_ot_font_set_funcs(chain.parent.get());
    chain.upem = hb_face_get_upem(face);
    hb_font_set_scale(chain.parent.get(), chain.upem, chain.upem);
    chain.base.reset(hb_font_create_sub_font(chain.parent.get()));
    hb_font_set_variations(chain.base.get(), nullptr, 0);
    chain.variation.reset(hb_font_create_sub_font(chain.base.get()));
    const hb_variation_t bold = {HB_TAG('w', 'g', 'h', 't'), 700};
    hb_font_set_variations(chain.variation.get(), &bold, 1);
    return chain;
}

minikin::MinikinPaint paint(float size, float scaleX = 1, bool vertical = false) {
    minikin::MinikinPaint p;
    p.size = size;
    p.scaleX = scaleX;
    p.verticalText = vertical;
    p.localeListId = 1;
    return p;
}

minikin::MinikinExtent measure(bool patched, const HbFontUniquePtr& font,
                               const minikin::MinikinPaint& p) {
    minikin::MinikinExtent out;
    minikin::MinikinFont typeface;
    minikin::FontFakery fakery;
    if (patched) {
        minikin::patched::extentFontMetrics(font, typeface, p, fakery, &out);
    } else {
        minikin::original::extentFontMetrics(font, typeface, p, fakery, &out);
    }
    return out;
}

hb_font_extents_t marked() {
    hb_font_extents_t extents = {};
    extents.ascender = extents.descender = extents.line_gap = 1;
    return extents;
}

// What #1000 crashed on: a sub-font at 14 px whose parent was scaled to 0.
int backstop(hb_face_t* face) {
    HbFontUniquePtr parent(hb_font_create(face));
    hb_ot_font_set_funcs(parent.get());
    hb_font_set_scale(parent.get(), 0, 0);
    HbFontUniquePtr sub(hb_font_create_sub_font(parent.get()));
    hb_font_set_scale(sub.get(), 3584, 3584);

    hb_font_extents_t h = marked();
    hb_font_get_h_extents(sub.get(), &h);
    expect(h.ascender == 0 && h.descender == 0 && h.line_gap == 0,
           "h extents through a zero-scale parent are 0, as arm64 computes them");
    hb_font_extents_t v = marked();
    hb_font_get_v_extents(sub.get(), &v);
    expect(v.ascender == 0 && v.descender == 0 && v.line_gap == 0,
           "v extents through a zero-scale parent are 0");
    hb_font_extents_t base = marked();
    hb_ot_layout_get_font_extents2(sub.get(), HB_DIRECTION_LTR, HB_SCRIPT_HEBREW,
                                   hb_language_from_string("he", -1), &base);
    expect(base.ascender == 0 && base.descender == 0,
           "hb_ot_layout_get_font_extents2 through a zero-scale parent gives 0");
    hb_codepoint_t glyph = 0;
    hb_font_get_nominal_glyph(sub.get(), 0x05D0, &glyph);  // HEBREW LETTER ALEF
    expect(glyph != 0, "the font maps U+05D0");
    expect(hb_font_get_glyph_h_advance(sub.get(), glyph) == 0,
           "a glyph advance through a zero-scale parent is 0");
    expect(hb_font_get_glyph_v_advance(sub.get(), glyph) == 0,
           "a vertical glyph advance through a zero-scale parent is 0");
    return 0;
}

// FontCollection's extent cache misses once with size 0 on the base font and
// once with a real size on its variation sub-font. The real font has no BASE,
// so HarfBuzz takes its fallback, which scales through the parents.
int sequence(bool patched, hb_face_t* face) {
    Chain chain = makeChain(face);
    measure(patched, chain.base, paint(0));
    minikin::MinikinExtent extent = measure(patched, chain.variation, paint(14));
    std::printf("sequence (%s minikin): ascent %g descent %g\n",
                patched ? "patched" : "unpatched", extent.ascent, extent.descent);
    return 0;
}

struct Step {
    bool variation;
    float size, scaleX;
    bool vertical;
    // Whether the step has an extent. BASE scales horizontal extents by the y
    // scale and vertical ones by the x scale; below 1/256 px a scale is 0.
    bool extent;
};

void report(const char* name, const Step& s, const minikin::MinikinExtent& want,
            const minikin::MinikinExtent& got) {
    std::printf("  %s: %s size %g scaleX %g %s: want %g/%g got %g/%g%s\n", name,
                s.variation ? "variation" : "base", s.size, s.scaleX,
                s.vertical ? "vertical" : "horizontal", want.ascent, want.descent, got.ascent,
                got.descent, s.extent ? ", an extent due" : ", no extent due");
}

bool matches(const Step& s, const minikin::MinikinExtent& want,
             const minikin::MinikinExtent& got) {
    return want.ascent == got.ascent && want.descent == got.descent &&
           s.extent == (got.ascent < 0 && got.descent > 0);
}

// Every size, on fresh chains, measures exactly as the unpatched code did,
// with an extent where one is due.
bool sameOnFreshChains(hb_face_t* face, const char* name) {
    const Step steps[] = {
        {false, 14, 1, false, true},     {false, 9.5f, 1, false, true},
        {false, 42, 1.5f, false, true},  {false, 20, 1, true, true},
        {false, 16, 0, false, true},     {false, 16, 0, true, false},
        {false, 0, 1, false, false},     {false, 1.0f / 512, 1, false, false},
        {false, 1.0f / 512, 1000, true, true},
        {false, 7, 2, true, true},
    };
    bool same = true;
    for (const Step& s : steps) {
        for (bool variation : {false, true}) {
            Step step = s;
            step.variation = variation;
            Chain a = makeChain(face);
            Chain b = makeChain(face);
            const minikin::MinikinPaint p = paint(step.size, step.scaleX, step.vertical);
            minikin::MinikinExtent want = measure(false, variation ? a.variation : a.base, p);
            minikin::MinikinExtent got = measure(true, variation ? b.variation : b.base, p);
            if (!matches(step, want, got)) {
                report(name, step, want, got);
                same = false;
            }
        }
    }
    return same;
}

// A run of sizes, 0 among them, on one chain each: the unpatched code on
// chain A, the patched code on chain B, compared step by step. The unpatched
// code leaves each size on the shared fonts it measures.
bool sameThroughHistory(hb_face_t* face, const char* name) {
    const Step steps[] = {
        {false, 14, 1, false, true},     {true, 0, 1, false, false},
        {false, 0, 1, false, false},     {true, 14, 1, false, true},
        {false, 42, 1.5f, false, true},  {true, 9.5f, 1, true, true},
        {false, 1.0f / 512, 1000, true, true},
        {true, 1.0f / 512, 1, false, false},
        {false, 20, 1, true, true},      {true, 42, 1.5f, false, true},
        {false, 0, 1, true, false},      {false, 14, 1, false, true},
        {true, 14, 1, false, true},      {false, 7, 2, true, true},
    };
    Chain a = makeChain(face);
    Chain b = makeChain(face);
    bool same = true;
    for (const Step& s : steps) {
        const minikin::MinikinPaint p = paint(s.size, s.scaleX, s.vertical);
        minikin::MinikinExtent want = measure(false, s.variation ? a.variation : a.base, p);
        minikin::MinikinExtent got = measure(true, s.variation ? b.variation : b.base, p);
        if (!matches(s, want, got)) {
            report(name, s, want, got);
            same = false;
        }
    }
    return same;
}

bool near(float a, float b) {
    return std::fabs(a - b) < 0.05f;
}

int check(hb_face_t* face, hb_face_t* variableFace) {
    backstop(face);
    sequence(true, face);
    expect(true, "size 0 on the base font, then a measurement through its sub-font");
    sequence(false, face);
    expect(true, "the same with unpatched minikin: the HarfBuzz patch alone avoids the trap");

    hb_face_t* based = withBase(face, kBase, sizeof(kBase));
    hb_face_t* variable = withBase(variableFace, kVariableBase, sizeof(kVariableBase));

    {
        Chain chain = makeChain(based);
        measure(true, chain.base, paint(0));
        measure(true, chain.base, paint(37.5f, 1.25f));
        measure(true, chain.variation, paint(11));
        int x = 0, y = 0;
        hb_font_get_scale(chain.base.get(), &x, &y);
        expect(x == static_cast<int>(chain.upem) && y == static_cast<int>(chain.upem),
               "measuring leaves the shared base font at its upem scale");
        hb_font_get_scale(chain.variation.get(), &x, &y);
        expect(x == static_cast<int>(chain.upem) && y == static_cast<int>(chain.upem),
               "measuring leaves the cached variation font at its scale");
        minikin::MinikinExtent extent = measure(true, chain.variation, paint(14));
        // 901 and -301 units at 14 px.
        expect(near(extent.ascent, -12.61f) && near(extent.descent, 4.21f),
               "after size 0, the variation font measures BASE's extents at 14 px");
    }

    {
        // The variable font's Device tables: a measurement keeps the font's
        // variation coordinates and the ppem of its own size.
        Chain chain = makeChain(variable);
        minikin::MinikinExtent regular = measure(true, chain.base, paint(14));
        minikin::MinikinExtent bold = measure(true, chain.variation, paint(14));
        minikin::MinikinExtent big = measure(true, chain.base, paint(28));
        std::printf("variable font: 14 px wght 400 %g/%g, wght 700 %g/%g; 28 px wght 400 %g/%g\n",
                    regular.ascent, regular.descent, bold.ascent, bold.descent, big.ascent,
                    big.descent);
        expect(near(bold.ascent - regular.ascent, -99 * 14 / 1000.0f),
               "wght 700 moves the ascent by the variation store's 99 units");
        expect(near(regular.descent - big.descent / 2, -1),
               "the hinting device moves the descent by 1 px at 14 ppem");
    }

    expect(sameOnFreshChains(based, "Noto Sans Hebrew with BASE"),
           "every size measures exactly as the unpatched code, with an extent where one is due");
    expect(sameOnFreshChains(variable, "variable font with BASE"),
           "the same on the variable font, through its variations and hinting");
    expect(sameThroughHistory(based, "Noto Sans Hebrew with BASE"),
           "a run of sizes on one chain, 0 among them, measures as the unpatched code");
    expect(sameThroughHistory(variable, "variable font with BASE"),
           "the same run on the variable font");

    hb_face_destroy(variable);
    hb_face_destroy(based);
    return failures ? 1 : 0;
}

hb_face_t* load(const char* path) {
    hb_blob_t* blob = hb_blob_create_from_file_or_fail(path);
    if (!blob) {
        std::fprintf(stderr, "cannot read %s\n", path);
        std::exit(2);
    }
    hb_face_t* face = hb_face_create(blob, 0);
    hb_blob_destroy(blob);
    return face;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr,
                     "usage: %s <font> <variable-font> "
                     "check|backstop|sequence-original|sequence-patched\n",
                     argv[0]);
        return 2;
    }
    hb_face_t* face = load(argv[1]);
    hb_face_t* variableFace = load(argv[2]);
    const char* mode = argv[3];
    int code;
    if (!std::strcmp(mode, "check")) {
        code = check(face, variableFace);
    } else if (!std::strcmp(mode, "backstop")) {
        code = backstop(face);
    } else if (!std::strcmp(mode, "sequence-original")) {
        code = sequence(false, face);
    } else if (!std::strcmp(mode, "sequence-patched")) {
        code = sequence(true, face);
    } else {
        code = 2;
    }
    hb_face_destroy(variableFace);
    hb_face_destroy(face);
    std::fflush(stdout);
    return code ? code : (failures ? 1 : 0);
}
