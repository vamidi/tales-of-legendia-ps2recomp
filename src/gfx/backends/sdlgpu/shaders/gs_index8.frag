#version 450

// Expands an 8-bit indexed texture from the CT32 target that drew it, sparing a
// readback. A page is the same 8 KiB in both formats; `placement` maps a texel
// of a page to its target pixel and byte, built from the CPU swizzle tables.
// The same shader supports 4-bit indices (second placement half, 128x128 per
// page) and a raw-index output mode that writes only the index value back into
// an R8 index image instead of looking up the palette.

layout(set = 2, binding = 0) uniform sampler2D target;
layout(set = 2, binding = 1) uniform sampler2D palette;
// For PSMT8 (rows 0..63) and PSMT4 (rows 64..191): one texel per page texel,
// holding the CT32 pixel holding it in R (x) and G (y), the byte in B and the
// PSMT4 high-nibble flag in A.
layout(set = 2, binding = 2) uniform sampler2D placement;
layout(set = 3, binding = 0) uniform Index8Params {
    // x: texture base page, y: texture pages per row,
    // z: target base page, w: target pages per row | resolution scale << 16,
    // plus bit 29 = PSMT4 layout, bit 30 = raw index output.
    uvec4 pages;
} params;
layout(location = 0) out vec4 outColor;

uvec4 bytesAt(sampler2D source, ivec2 position) {
    return uvec4(round(texelFetch(source, position, 0) * 255.0));
}

void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    const uint flags = params.pages.w;
    // Palette-only refresh of a CPU-sourced indexed texture: `target` is the
    // cached R8 index image (one byte per texel) instead of a CT32 target.
    if ((flags & 0x80000000u) != 0u) {
        uint index = uint(round(texelFetch(target, ivec2(p), 0).r * 255.0));
        outColor = texelFetch(palette, ivec2(index, 0), 0);
        return;
    }
    const bool rawIndex = (flags & 0x40000000u) != 0u;
    const bool t4 = (flags & 0x20000000u) != 0u;
    const uint pagesPerRow = max(flags & 0x1FFFu, 1u);
    const uint scale = max((flags >> 16u) & 0x1FFFu, 1u);
    const uint pageShift = t4 ? 7u : 6u;
    const uint texturePagesPerRow = max(params.pages.y, 1u);
    uint page =
        (params.pages.x + (p.y >> pageShift) * texturePagesPerRow + (p.x >> 7u)) & 511u;
    uint relative = (page + 512u - params.pages.z) & 511u;
    uvec2 origin = uvec2((relative % pagesPerRow) * 64u, (relative / pagesPerRow) * 32u);
    uint index;
    if (t4) {
        uvec4 place = bytesAt(placement, ivec2(p.x & 127u, 64u + (p.y & 127u)));
        uvec4 pixel = bytesAt(target, ivec2((origin + place.xy) * scale));
        uint packedByte = pixel[place.z];
        index = (packedByte >> (place.w * 4u)) & 0x0Fu;
    } else {
        uvec4 place = bytesAt(placement, ivec2(p.x & 127u, p.y & 63u));
        uvec4 pixel = bytesAt(target, ivec2((origin + place.xy) * scale));
        index = pixel[place.z];
    }
    if (rawIndex) {
        outColor = vec4(float(index) / 255.0, 0.0, 0.0, 1.0);
        return;
    }
    outColor = texelFetch(palette, ivec2(index, 0), 0);
}
