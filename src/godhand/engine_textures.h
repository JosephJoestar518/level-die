#pragma once

#include <cstdint>
#include <memory>
#include <vector>

// The new engine's view of the GS texture state (prime directive 7, docs/ENGINE.md): follows the GIF packets for the TEX0
// settings and the images uploaded to GS memory, keeps its own copy of that memory in the GS's layout, and decodes a texture
// to RGBA for the GPU.
namespace godhand::engine
{
    // Feeds one GIF packet (PS2Memory::submitGifPacket order; any thread).
    void observeGif(int path, const uint8_t *data, uint32_t sizeBytes);

    // A texture as it is in GS memory at one moment: the game uploads different textures to the same address within a
    // frame, so a draw must keep what was there when it was issued. Immutable once taken.
    struct TextureRef
    {
        uint64_t tex0 = 0u;
        uint32_t width = 0u, height = 0u;
        std::vector<uint32_t> texels;  // raw colors in the texture's format, or palette indexes
        std::vector<uint32_t> palette; // raw colors in the palette's format; empty for a direct-color texture
        // The picture decode() makes of the two, made when the texture is read (on the VU thread) so the view's frame
        // that first draws it only has to send it: decoding there made frames of 20 to 56 ms when a few new textures
        // came at once. `texels` and `palette` are emptied once this is made.
        std::vector<uint8_t> rgba;
        int lowestAlpha = 255; // of `rgba`
        uint64_t id = 0u;              // from the contents and the TEX0 fields that matter: equal ids decode to equal pictures
        // TEXA when the texture was read: the alpha of 16-bit colors (TA0 for a clear alpha bit, TA1 for a set one) and of
        // 24-bit colors (TA0); with AEM, black is transparent.
        // shortcut: not part of the id; a texture read again under another TEXA keeps its first one. The game sets one value.
        uint64_t texa = 0u;
        // The name PCSX2 gives the texture in its dumps and replacement packs (<packHash>-<packPalette>-<packBits>), made
        // only while wantPackNames is on: PCSX2's hash (XXH3) of the texels as they lie in GS memory, the same of the
        // palette's colors, and the format and size. packNamed is false for the formats this is not done for.
        uint64_t packHash = 0u, packPalette = 0u;
        uint32_t packBits = 0u;
        bool packNamed = false;
    };
    // The texture a drawing context (0 or 1) points at now; null if its format is not handled.
    std::shared_ptr<const TextureRef> snapshot(uint32_t context);

    // The GS settings a draw depends on besides its texture, as they are when it is issued.
    struct DrawState
    {
        uint64_t alpha = 0u; // ALPHA register (the blend equation)
        bool blended = false, depthTest = true, depthWrite = true;
        // The rectangle the GS draws into (SCISSOR moved by XYOFFSET), in GS drawing coordinates: the picture. For the scene
        // it is 512 wide around 2048 and 224 (fields) or 448 (frames, the 60 FPS mode) high. right <= left: not known.
        float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
        // Fog (PRIM's FGE): each vertex carries an amount F, and the GS draws F x color + (1 - F) x this color.
        bool fog = false;
        uint32_t fogColor = 0u; // FOGCOL: red in the low byte
        // CLAMP: how texture coordinates outside the texture are treated (WMS, WMT and the region), for textured draws.
        uint64_t clamp = 0u;
        // TEST: the alpha test (ATE bit 0, ATST 1-3, AREF 4-11, AFAIL 12-13) and the depth test (ZTE 16, ZTST 17-18).
        uint32_t test = 0u;
        // The largest Z the depth buffer's format holds (ZBUF's PSM): a larger Z is drawn as this one. God Hand's buffer is
        // 16 bits (PSMZ16S).
        uint32_t zMax = 0xFFFFFFu;
        // FRAME: which picture in GS memory is drawn into (FBP, the address in units of 32 blocks) and which of its bits
        // are kept as they are (FBMSK; FF000000 keeps the alpha).
        uint32_t frame = 0u, frameMask = 0u;
    };
    DrawState drawState(uint32_t context, uint32_t prim);

    // Primitives the GS is sent ready-made, in screen coordinates: the HUD, the menus, effects built on the EE, and the output
    // of VU1 programs the engine does not read itself. Triangles (three vertices each; sprites become two).
    struct ScreenVertex
    {
        float x, y;      // GS drawing coordinates (pixels)
        float w;         // view depth (1 / Q) for perspective-textured vertices; 0 = flat (no depth)
        float u, v;      // texture coordinates, 0..1 over the texture
        uint8_t rgba[4]; // as the GS has them (0x80 = 1.0)
        uint8_t fog = 255; // XYZF2's F: 255 = no fog
        uint32_t z = 0u;   // the GS's Z as kicked (XYZF2: 24 bits, XYZ2: 32)
    };
    struct ScreenBatch
    {
        std::shared_ptr<const TextureRef> texture; // null = untextured
        // The texture is a picture the GS drew itself (a frame, read as 32-bit color): its FBP and the TEX0 it is read
        // with. -1 = not one. `texture` is null then; texture coordinates are still 0..1 over TEX0's size.
        int sourceFrame = -1;
        uint64_t sourceTex0 = 0u;
        DrawState state;
        std::vector<ScreenVertex> vertices;
        bool clear = false; // a full-screen untextured batch with the depth test set to always: the game's frame clear
        bool fade = false;  // the same, but blended: the game's fade over the picture (drawn like any batch)
    };
    // Called with each finished batch, on the thread that fed the packet. Path 1 (VU1's output) is only read while wanted.
    void setScreenSink(void (*sink)(ScreenBatch &&batch));
    void wantPath1(bool wanted);
    // Whether new textures get their pack name (see TextureRef::packHash): only needed with replacement textures on.
    void wantPackNames(bool wanted);
    // How many settings (TEX0, ALPHA, ...) VU1 programs have sent in their own packets so far (a study counter).
    uint64_t path1Settings();

    struct DecodedTexture
    {
        uint32_t width = 0u, height = 0u;
        std::vector<uint8_t> rgba; // 8 bits each, alpha as the GS has it (0x80 = opaque)
    };
    void decode(const TextureRef &ref, DecodedTexture &out);
}
