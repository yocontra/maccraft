/* sprite_sheet.c - baked, shaded block faces written straight into the
 * screen's pixels as 32-bit RGB words.
 *
 * Why direct writes: on this guest every CopyBits/CopyMask/CopyDeepMask route
 * from an offscreen bitmap drew nothing or drew white, while a self-copy of the
 * screen's own bits landed. The device PixMap is addressable once locked, so the
 * baked face words are written into it a row at a time.
 *
 * Two quantities have to be right, and both are now measured rather than
 * assumed (see the harness log: disp_left/top, portbits_left/top, first_sx/sy):
 *
 *   - the window's origin. A window port's portRect starts at 0,0 and
 *     LocalToGlobal is a no-op for it, but portBits.bounds holds the *negated*
 *     window position (-102,-40 for a window at (102,40)). So local to global is
 *     `local - bounds.left`.
 *   - the screen's row stride. A PixMap's rowBytes carries a flag in the high
 *     half, so the stride is `rowBytes & 0x3FFF`.
 */

#include <Gestalt.h>
#include <Memory.h>
#include <Palettes.h>
#include <QDOffscreen.h>
#include <Quickdraw.h>

#include "sprite_sheet.h"
#include "../game/art.h"
#include "../game/blocks.h"
#include "../game/bake.h"
#include "../game/dither.h"

#define kSpriteKinds kBlockKinds
#define kSpriteBands (kSpriteKinds * 3 * kSpriteShades)
/* A band is as tall as the tallest face: the top is 16 rows, a side 24. */
#define kSpriteBandH 24
#define kMaskRowBytes 4

/* Each band is baked straight into the 0x00RRGGBB words the screen takes, packed
 * without the transparent corners.  A face carries 256 inked texels either way
 * (tests/host/test_bake.c pins 256 for the top and 256 for a side: sixteen
 * texels in each of sixteen columns), so a top band is 256 words.
 *
 * A side face also has one empty row: for the 16-column parallelogram the last
 * of the 24 rows has no texels at all.  The draw has always treated an empty
 * row's run as the single column 0 pixel, so the packed block keeps one word
 * for it; 260 gives that word room and keeps the block 4-byte aligned. */
#define kTopBandRows   kBakeHeight
#define kTopBandWords  256
#define kSideBandRows  kBakeSideHeight
#define kSideBandWords 260

static unsigned long sTopWords[kSpriteKinds * kSpriteShades * kTopBandWords];
static unsigned short sTopRowStart[kSpriteKinds * kSpriteShades][kTopBandRows];
static unsigned long sSideWords[kSpriteKinds * 2 * kSpriteShades * kSideBandWords];
static unsigned short sSideRowStart[kSpriteKinds * 2 * kSpriteShades][kSideBandRows];

/* Band number -> its word block and row-offset table, filled by BakeBand. */
static unsigned long *sBandWords[kSpriteBands];
static unsigned short *sBandRowStart[kSpriteBands];

static unsigned char sMaskSheet[kSpriteBands * kSpriteBandH * kMaskRowBytes];

/* The inked run of every sprite row, computed once at bake time. Every face row
 * is a single contiguous run, so the draw loop needs no mask scan at all: it
 * reads two bytes and copies. Scanning the mask per row per face was a third of
 * the frame's work. */
static unsigned char sRunFirst[kSpriteBands * kSpriteBandH];
static unsigned char sRunLast[kSpriteBands * kSpriteBandH];

/* Shading a face means moving the whole texture one ramp step down, not passing
 * every texel through Art_ShadeIndex: that maps each texel to a fixed step for
 * the given light level, which collapses a texture to one flat colour. This
 * table is the correct operation -- hue preserved, step reduced by the band's
 * shade and floored at the darkest step of the same hue. */
static unsigned char sShadeMap[kSpriteShades][kArtPaletteEntries];

/* The palette as whole 0x00RRGGBB words.  The guest runs at 32-bit direct colour
 * (measured: pixelSize 32, rowBytes 4096 for a 1024-wide screen) and Sprite_Init
 * refuses any other depth, so these are the only pixels that get written. */
static unsigned long sPixel32[kArtPaletteEntries];
static Rect sView;
static short sOriginX = 0;
static short sOriginY = 0;
static Boolean sReady = false;

static unsigned char sPixels[kBakePixels];
static unsigned char sPixelMask[kBakePixels];

static short BandOf(BlockID id, short face, short shade)
{
    short kind = (short)id - 1;

    if (kind < 0) {
        kind = 0;
    }
    if (kind >= kSpriteKinds) {
        kind = kSpriteKinds - 1;
    }
    if (face < 0 || face > 2) {
        face = 0;
    }
    if (shade < 0 || shade >= kSpriteShades) {
        shade = 0;
    }
    return (short)((kind * 3 + face) * kSpriteShades + shade);
}

short Sprite_ShadeStep(short factor)
{
    if (factor >= 231) {
        return 0;
    }
    if (factor >= 180) {
        return 1;
    }
    if (factor >= 128) {
        return 2;
    }
    return 3;
}

static void BuildRGBTable(void)
{
    int i;

    for (i = 0; i < kArtPaletteEntries; i++) {
        unsigned short r, g, b;

        Art_RGBColor(i, &r, &g, &b);
        sPixel32[i] = ((unsigned long)(r >> 8) << 16) |
                      ((unsigned long)(g >> 8) << 8) |
                      (unsigned long)(b >> 8);
    }
}

static void BuildShadeMap(void)
{
    short shade;
    short i;

    for (shade = 0; shade < kSpriteShades; shade++) {
        for (i = 0; i < kArtPaletteEntries; i++) {
            short hue = (short)(i & ~3);
            short step = (short)(i & 3);
            short out = (short)(step - shade);

            if (out < 0) {
                out = 0;
            }
            sShadeMap[shade][i] = (unsigned char)(hue + out);
        }
    }
}

/* Bands whose mask has holes need the slow draw path: the fast path copies a
 * whole run and would paint the holes. Only water uses this. */
static unsigned char sBandHoles[kSpriteBands];

static short TopBandIndex(short kind, short shade)
{
    return (short)(kind * kSpriteShades + shade);
}

static short SideBandIndex(short kind, short face, short shade)
{
    return (short)(((kind * 2 + (face - 1)) * kSpriteShades) + shade);
}

/* Bake one band: shade and dither every pixel, record the mask and the inked
 * run of each row, and pack the final screen words.  The words are exactly what
 * the draw loop used to look up per pixel; packing them without the transparent
 * corners is what lets the draw copy them in order. */
static void BakeBand(BlockID id, short face, short shade)
{
    short kind = (short)id - 1;
    short width, height, band, bandStart, row, col;
    unsigned short offset = 0;
    unsigned long rowWords[kBakeWidth];
    Ptr maskBase;

    if (kind < 0) {
        kind = 0;
    }
    if (kind >= kSpriteKinds) {
        kind = kSpriteKinds - 1;
    }
    if (face < 0 || face > 2) {
        face = 0;
    }
    if (shade < 0 || shade >= kSpriteShades) {
        shade = 0;
    }

    width = Bake_FaceWidth(face);
    height = Bake_FaceHeight(face);
    band = BandOf(id, face, shade);
    bandStart = (short)(band * kSpriteBandH);
    maskBase = (Ptr)sMaskSheet + (long)bandStart * kMaskRowBytes;

    if (face == kBlockFaceTop) {
        short index = TopBandIndex(kind, shade);

        sBandWords[band] = sTopWords + (long)index * kTopBandWords;
        sBandRowStart[band] = sTopRowStart[index];
    }
    else {
        short index = SideBandIndex(kind, face, shade);

        sBandWords[band] = sSideWords + (long)index * kSideBandWords;
        sBandRowStart[band] = sSideRowStart[index];
    }

    for (row = 0; row < height; row++) {
        /* Continuous shade in sixteenths: the band's own step, darker towards
         * the base of a side face. The fractional part is spent by ordered
         * dithering between two ramp steps, which is how four palette steps
         * produce a smooth gradient instead of three visible bands. */
        short shadeX16 = (short)(shade * 16 + (face != 0 ? (row * 48) / height : 0));
        short step = (short)(shadeX16 / 16);
        short fraction = (short)(shadeX16 % 16);
        const unsigned char *src = sPixels + (long)row * width;
        const unsigned char *cov = sPixelMask + (long)row * width;
        /* Water is drawn as a checkerboard so the bed shows through: there is no
         * alpha on this display, and a 50 % mask is how a classic Mac draws
         * transparency. */
        Boolean perforate = (Boolean)(id == kBlockWater || id == kBlockLeaves);
        Ptr mrow = maskBase + (long)row * kMaskRowBytes;
        unsigned long *dst = sBandWords[band] + offset;
        short first = -1;
        short last = -1;

        for (col = 0; col < kMaskRowBytes; col++) {
            mrow[col] = 0;
        }

        for (col = 0; col < width; col++) {
            unsigned char texel = src[col];

            /* Shade AND contact gradient: the shade band picks the ramp step
             * and the row term darkens it towards the base of a side face.
             * Without this every band was identical and the whole lighting
             * model never reached the screen. */
            short useStep = step;

            if (fraction > 0 && Dither_On(col, row, fraction)) {
                useStep = (short)(step + 1);
            }
            if (useStep >= kSpriteShades) {
                useStep = kSpriteShades - 1;
            }
            rowWords[col] =
                sPixel32[sShadeMap[useStep][texel < kArtPaletteEntries ? texel : 0]];
            /* A quarter of the water pixels are left unpainted: with no alpha,
             * a sparse hole pattern reads as depth, while 50 % looked like a
             * screen door. */
            /* Water gets a sparse quarter-hole pattern (depth); leaves get a
             * denser diagonal one, so a tree reads as foliage with sky in it
             * rather than a solid green blob. */
            if (cov[col] &&
                !(id == kBlockWater && (((col + 2 * row) & 3) == 0)) &&
                !(id == kBlockLeaves && face == 0 && (((col * 3 + row * 5) & 7) == 0))) {
                mrow[col >> 3] |= (unsigned char)(0x80 >> (col & 7));
                if (first < 0) {
                    first = col;
                }
                last = col;
            }
        }
        if (perforate) {
            sBandHoles[band] = 1;
        }

        sRunFirst[bandStart + row] = (unsigned char)(first < 0 ? 0 : first);
        sRunLast[bandStart + row] = (unsigned char)(last < 0 ? 0 : last);
        sBandRowStart[band][row] = offset;

        /* Rows are one contiguous run, and the runs of a face's silhouette add
         * up to exactly kTopBandWords/kSideBandWords (the bake tests pin 256 and
         * 128), so this cannot write past the block. */
        if (first < 0) {
            first = 0;
            last = 0;
        }
        for (col = first; col <= last; col++) {
            *dst++ = rowWords[col];
        }
        offset = (unsigned short)(offset + (last - first) + 1);
    }
}

Boolean Sprite_Init(void)
{
    GDHandle gd = GetMainDevice();
    short id, face, shade;

    if (sReady) {
        return true;
    }
    if (gd == NULL || (*gd)->gdPMap == NULL) {
        return false;
    }
    /* Only the 32-bit path is implemented. Switch the main device to 32-bit
     * colour when Color QuickDraw supports it; otherwise stand down and let
     * the QuickDraw renderer take over. */
    if ((*(*gd)->gdPMap)->pixelSize != 32) {
        long qdVer = 0;

        if (Gestalt(gestaltQuickdrawVersion, &qdVer) == noErr &&
            qdVer >= gestalt32BitQD &&
            HasDepth(gd, 32, 1 << gdDevType, 1) != 0) {
            SetDepth(gd, 32, 1 << gdDevType, 1);
        }
    }
    if ((*(*gd)->gdPMap)->pixelSize != 32) {
        return false;
    }

    BuildRGBTable();
    BuildShadeMap();

    for (id = 1; id <= kSpriteKinds; id++) {
        for (face = 0; face < 3; face++) {
            /* Bake the texture once, unshaded; the four shade bands are that
             * same pixel art with its ramp step shifted, so the texture survives
             * and the face still darkens as a whole. */
            Bake_Face(Art_Texture((BlockID)id, face), face, sPixels, sPixelMask);
            for (shade = 0; shade < kSpriteShades; shade++) {
                BakeBand((BlockID)id, face, shade);
            }
        }
    }

    sReady = true;
    return true;
}

/* True only while the direct 32-bit writer is safe. The depth is re-checked on
 * every call, not just at init: the guest can change screen mode under us -- a
 * screen saver, a resolution change -- and stepping four bytes per pixel
 * through a narrower buffer turns the display into a kaleidoscope of the
 * framebuffer written past the end of each row. When this says no, every caller
 * already has a QuickDraw path to fall back on. */
Boolean Sprite_Ready(void)
{
    GDHandle gd;

    if (!sReady) {
        return false;
    }
    gd = GetMainDevice();
    if (gd == NULL || (*gd)->gdPMap == NULL) {
        return false;
    }
    return (Boolean)((*(*gd)->gdPMap)->pixelSize == 32);
}

/* Cached screen state for the duration of a frame. Locking the device PixMap
 * once per frame instead of once per face, and caching baseAddr/stride, removes
 * three quarters of the drawing overhead on this machine. */
static Ptr sScreenBase = NULL;
static short sScreenRowBytes = 0;
static short sScreenWidth = 1024;
static short sScreenHeight = 768;

void Sprite_BeginFrame(void)
{
    GDHandle gd = GetMainDevice();

    sScreenBase = NULL;
    if (gd == NULL || (*gd)->gdPMap == NULL) {
        return;
    }
    if (!LockPixels((*gd)->gdPMap)) {
        return;
    }
    sScreenBase = (*(*gd)->gdPMap)->baseAddr;
    sScreenRowBytes = (short)((*(*gd)->gdPMap)->rowBytes & 0x3FFF);
    sScreenHeight = (short)((*gd)->gdRect.bottom - (*gd)->gdRect.top);
    sScreenWidth = (short)(sScreenRowBytes / 4);
    if (sScreenWidth > (short)((*gd)->gdRect.right - (*gd)->gdRect.left)) {
        sScreenWidth = (short)((*gd)->gdRect.right - (*gd)->gdRect.left);
    }
}

void Sprite_EndFrame(void)
{
    GDHandle gd = GetMainDevice();

    if (sScreenBase != NULL && gd != NULL && (*gd)->gdPMap != NULL) {
        UnlockPixels((*gd)->gdPMap);
    }
    sScreenBase = NULL;
}

/* A filled rectangle written through the same pixel path as the sprites. The
 * HUD uses this because QuickDraw's fills inside the play area do not survive:
 * the world is written straight to screen memory, and anything QuickDraw paints
 * afterwards is at the mercy of the update clip. */
void Sprite_FillRect(const Rect *r, unsigned long rgb)
{
    short x, y;
    short viewLeft, viewRight, viewTop, viewBottom;

    if (!sReady || sScreenBase == NULL || r == NULL) {
        return;
    }
    viewLeft = (short)(sView.left + sOriginX);
    viewRight = (short)(sView.right + sOriginX);
    viewTop = (short)(sView.top + sOriginY);
    viewBottom = (short)(sView.bottom + sOriginY);

    for (y = (short)(r->top + sOriginY); y < (short)(r->bottom + sOriginY); y++) {
        unsigned long *line;

        if (y < viewTop || y >= viewBottom || y < 0 || y >= sScreenHeight) {
            continue;
        }
        line = (unsigned long *)(sScreenBase + (long)y * sScreenRowBytes);
        for (x = (short)(r->left + sOriginX); x < (short)(r->right + sOriginX); x++) {
            if (x < viewLeft || x >= viewRight || x < 0 || x >= sScreenWidth) {
                continue;
            }
            line[x] = rgb;
        }
    }
}

/* Move the pixels inside r by (dx, dy), leaving the vacated band untouched.
 *
 * This is what makes a camera pan cheap: the previous frame is shifted and only
 * the exposed strip is redrawn, instead of recomposing two thousand faces. Rows
 * are copied in the direction that cannot overwrite source data, and the copy
 * within a row uses memmove semantics for the same reason. */
void Sprite_ScrollRect(const Rect *r, short dx, short dy)
{
    short y, yStart, yEnd, yStep;
    short x0, x1;
    short width;

    if (!sReady || sScreenBase == NULL || r == NULL || (dx == 0 && dy == 0)) {
        return;
    }
    if (dx <= -sScreenWidth || dx >= sScreenWidth || dy <= -sScreenHeight || dy >= sScreenHeight) {
        return;
    }

    x0 = (short)(r->left + sOriginX);
    x1 = (short)(r->right + sOriginX);
    if (x0 < 0) {
        x0 = 0;
    }
    if (x1 > sScreenWidth) {
        x1 = sScreenWidth;
    }
    width = (short)(x1 - x0);
    if (width <= 0) {
        return;
    }

    /* Vertical order: walking down would overwrite rows that are still to be
     * read when dy is positive, so positive deltas walk upwards. */
    if (dy > 0) {
        yStart = (short)(r->bottom + sOriginY - 1);
        yEnd = (short)(r->top + sOriginY - 1);
        yStep = -1;
    }
    else {
        yStart = (short)(r->top + sOriginY);
        yEnd = (short)(r->bottom + sOriginY);
        yStep = 1;
    }

    for (y = yStart; y != yEnd; y = (short)(y + yStep)) {
        short srcY = (short)(y - dy);
        Ptr dst;
        Ptr src;
        short copyX0;
        short copyWidth;

        if (y < 0 || y >= sScreenHeight || srcY < 0 || srcY >= sScreenHeight) {
            continue;
        }
        dst = sScreenBase + (long)y * sScreenRowBytes;
        src = sScreenBase + (long)srcY * sScreenRowBytes;

        if (dx > 0) {
            copyX0 = (short)(x0 + dx);
            copyWidth = (short)(width - dx);
        }
        else {
            copyX0 = x0;
            copyWidth = (short)(width + dx);
        }
        if (copyWidth <= 0) {
            continue;
        }

        /* BlockMoveData is the Toolbox's copy, and it handles overlapping
         * blocks, so one call per row replaces a hand loop of a hundred and
         * ninety word moves. This is the whole cost of a pan -- the frame is
         * 480 thousand pixels and has to move either way -- so it is worth
         * letting the ROM do it in MOVEM. */
        BlockMoveData(src + (long)copyX0 * 4 - (long)dx * 4,
                      dst + (long)copyX0 * 4,
                      (long)copyWidth * 4);
    }
}

/*
 * Save-under: copy a rectangle of screen pixels out and back.
 *
 * This is how an overlay (the hover ring, the figure) moves without damaging
 * anything: the pixels it covered are put back, so nothing has to be redrawn
 * underneath it. The rect is in local coordinates like every other sprite call,
 * and `stride` is the width of the square buffer in pixels.
 */
void Sprite_ReadRect(const Rect *r, unsigned long *buf, short stride)
{
    short x, y;

    if (!sReady || sScreenBase == NULL || r == NULL || buf == NULL) {
        return;
    }

    for (y = 0; y < stride; y++) {
        short sy = (short)(r->top + sOriginY + y);
        unsigned long *line;

        if (sy < 0 || sy >= sScreenHeight) {
            continue;
        }
        line = (unsigned long *)(sScreenBase + (long)sy * sScreenRowBytes);
        for (x = 0; x < stride; x++) {
            short sx = (short)(r->left + sOriginX + x);

            buf[(long)y * stride + x] =
                (sx < 0 || sx >= sScreenWidth) ? 0 : line[sx];
        }
    }
}

void Sprite_WriteRect(const Rect *r, const unsigned long *buf, short stride)
{
    short x, y;

    if (!sReady || sScreenBase == NULL || r == NULL || buf == NULL) {
        return;
    }

    for (y = 0; y < stride; y++) {
        short sy = (short)(r->top + sOriginY + y);
        unsigned long *line;

        if (sy < 0 || sy >= sScreenHeight) {
            continue;
        }
        line = (unsigned long *)(sScreenBase + (long)sy * sScreenRowBytes);
        for (x = 0; x < stride; x++) {
            short sx = (short)(r->left + sOriginX + x);

            if (sx >= 0 && sx < sScreenWidth) {
                line[sx] = buf[(long)y * stride + x];
            }
        }
    }
}

void Sprite_SetView(const Rect *view)
{
    if (view != NULL) {
        sView = *view;
    }
}

/* The window's global position. Callers pass the rectangle the window was
 * created at; it is simpler and safer than reading it back, since
 * portBits.bounds stores the negation of it. */
void Sprite_SetOrigin(short dx, short dy)
{
    sOriginX = dx;
    sOriginY = dy;
}

void Sprite_Dispose(void)
{
    sReady = false;
}

/* Harness probes: Sprite_Probe[0] != 0 makes Sprite_Draw return immediately, so
 * the cost of the copy can be separated from the cost of deciding to draw;
 * [1] counts calls. */
long Sprite_Probe[2];

void Sprite_Draw(short left, short top, BlockID id, short face, short shade)
{
    Sprite_DrawScaled(left, top, id, face, shade, 1);
}

/* One face, optionally magnified by an integer factor. Scale 2 is used for the
 * held block in the corner, which is the one place the game shows a block bigger
 * than the world draws it. */
void Sprite_DrawScaled(short left, short top, BlockID id, short face, short shade, short scale)
{
    short band;
    short width;
    short height;
    short row, col;
    short bandStart;
    short originX;
    short originY;
    short viewLeft, viewRight, viewTop, viewBottom;
    short firstRow, lastRow;
    const unsigned long *bandWords;
    const unsigned short *rowStart;
    Ptr rowBase;

    if (!sReady || id == 0 || sScreenBase == NULL) {
        return;
    }
    Sprite_Probe[1]++;
    if (Sprite_Probe[0] != 0) {
        return;
    }

    band = BandOf(id, face, shade);
    width = Bake_FaceWidth(face);
    height = Bake_FaceHeight(face);

    originX = (short)(left + sOriginX);
    originY = (short)(top + sOriginY);

    viewLeft = (short)(sView.left + sOriginX);
    viewRight = (short)(sView.right + sOriginX);
    viewTop = (short)(sView.top + sOriginY);
    viewBottom = (short)(sView.bottom + sOriginY);

    if (originX >= viewRight || (short)(originX + width) <= viewLeft) {
        return;
    }
    if (originY >= sScreenHeight || (short)(originY + height) <= 0) {
        return;
    }
    if (originX >= sScreenWidth) {
        return;
    }
    if (originY >= viewBottom || (short)(originY + height) <= viewTop) {
        return;
    }

    /* Only the rows inside the play area need visiting at all. The screen is a
     * second bound, not an implied one: the window can be dragged so its body
     * hangs below the screen, and the view rect moves with it, so clamping to
     * the view alone let the row loop write past the end of the device PixMap --
     * up to 23 rows of a side face. Sprite_FillRect always clamped; this did
     * not. */
    firstRow = (short)(viewTop - originY);
    if (firstRow < 0) {
        firstRow = 0;
    }
    lastRow = (short)(viewBottom - originY);
    if (lastRow > height) {
        lastRow = height;
    }
    if ((short)(originY + lastRow) > sScreenHeight) {
        lastRow = (short)(sScreenHeight - originY);
    }
    if (firstRow >= lastRow) {
        return;
    }

    bandStart = (short)(band * kSpriteBandH);
    bandWords = sBandWords[band];
    rowStart = sBandRowStart[band];
    /* One multiply for the first row, then the pointer walks: the old code did a
     * multiply per row per face, which is 32,000 multiplies a frame. */
    rowBase = sScreenBase + (long)(originY + firstRow) * sScreenRowBytes;

    /* The depth branch is hoisted out of the row loop: one test per face instead
     * of one per row. */
    if (scale == 2) {
        /* Two-by-two magnification: each source pixel fills a 2x2 destination
         * square, written as two words per row into two consecutive rows. */
        for (row = firstRow; row < lastRow; row++) {
            short srcRow = (short)(bandStart + row);
            short first = sRunFirst[srcRow];
            short x0 = (short)(originX + first * 2);
            short x1;
            short dstRow = (short)(originY + row * 2);
            const unsigned long *w = bandWords + rowStart[row];
            unsigned long *line;
            unsigned long *line2;

            if (dstRow < 0 || (short)(dstRow + 1) >= sScreenHeight) {
                continue;
            }
            x1 = (short)(originX + (sRunLast[srcRow] + 1) * 2);
            if (x0 < viewLeft) {
                x0 = viewLeft;
            }
            if (x1 > viewRight) {
                x1 = viewRight;
            }
            if (x0 >= x1) {
                continue;
            }
            line = (unsigned long *)(sScreenBase + (long)dstRow * sScreenRowBytes) + x0;
            line2 = (unsigned long *)((Ptr)line + sScreenRowBytes);
            for (col = x0; col < x1; col++, line++, line2++) {
                unsigned long word = w[((col - originX) >> 1) - first];

                *line = word;
                *line2 = word;
            }
        }
        return;
    }

    if (sBandHoles[band]) {
        Ptr holeMask = (Ptr)sMaskSheet + (long)bandStart * kMaskRowBytes;

        /* Per-pixel: the mask has holes, so a run copy would fill them. */
        for (row = firstRow; row < lastRow; row++, rowBase += sScreenRowBytes) {
            short srcRow = (short)(bandStart + row);
            short first = sRunFirst[srcRow];
            Ptr mrow = holeMask + (long)row * kMaskRowBytes;
            const unsigned long *w = bandWords + rowStart[row];
            unsigned long *line = (unsigned long *)rowBase;

            for (col = 0; col < width; col++) {
                short x = (short)(originX + col);

                if (x < viewLeft || x >= viewRight || x < 0 || x >= sScreenWidth) {
                    continue;
                }
                if ((mrow[col >> 3] & (unsigned char)(0x80 >> (col & 7))) == 0) {
                    continue;
                }
                line[x] = w[col - first];
            }
        }
        return;
    }

    /* Every band is baked as words already, so the whole face is a copy: one
     * load and one store per pixel, no table lookup and no cache to miss. */
    for (row = firstRow; row < lastRow; row++, rowBase += sScreenRowBytes) {
        short srcRow = (short)(bandStart + row);
        short first = sRunFirst[srcRow];
        short x0 = (short)(originX + first);
        short x1 = (short)(originX + sRunLast[srcRow] + 1);
        const unsigned long *s = bandWords + rowStart[row];
        unsigned long *line;

        if (x0 < viewLeft) {
            x0 = viewLeft;
        }
        if (x1 > viewRight) {
            x1 = viewRight;
        }
        if (x0 >= x1) {
            continue;
        }
        line = (unsigned long *)rowBase + x0;
        s += (x0 - originX) - first;

        /* The run is contiguous and the source is never the destination, so
         * the ROM's own move can take the row.  Measured on the guest, three
         * alternating pairs in one session (field 6 of the stats receipt, full
         * launch frame, 484,194 painted pixels): 40, 41, 41 here against 47, 47,
         * 48 for the four-pixel unrolled store loop -- so the trap overhead is
         * repaid at these run lengths (~64-128 bytes).
         *
         * Compare builds in pairs, in one session: the same binary reads 39-40
         * in one session and 47-48 in another, so only the paired difference is
         * trustworthy.
         *
         * The water path above keeps its per-pixel loop: its holes must stay
         * clear, and a block move would paint them. */
        BlockMoveData((Ptr)s, (Ptr)line,
                      (unsigned long)(x1 - x0) * sizeof(unsigned long));

        /* Top faces carry their own edge one pixel outwards. Adjacent diamonds
         * meet on a diagonal and the rasterised edges leave a one-pixel gap; the
         * gap shows the top of the block below -- dirt under grass -- which read
         * as a brown crack zigzagging across every flat run of ground. The
         * overlap lands under the neighbour drawn next, so it is invisible. */
        if (face == kBlockFaceTop) {
            /* Top faces carry their own edge one pixel outwards: adjacent
             * diamonds leave a gap at the tile seams, and the gap shows the
             * block below as a brown crack across flat ground. Side faces are
             * left alone -- their silhouette is the reason a column has an
             * outline. */
            if (x0 > viewLeft && x0 > 0) {
                line[-1] = s[0];
            }
            if (x1 < viewRight && x1 < sScreenWidth) {
                line[x1 - x0] = s[x1 - x0 - 1];
            }
        }
    }
}
