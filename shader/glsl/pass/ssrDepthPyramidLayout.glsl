#ifndef VL_SSR_DEPTH_PYRAMID_LAYOUT_GLSL
#define VL_SSR_DEPTH_PYRAMID_LAYOUT_GLSL

const int SsrDepthLevelCount = 4;

ivec2 SsrDepthLevelSize(ivec2 extent, int level)
{
    int side = 1 << level;
    return (extent + side - 1) / side;
}

ivec2 SsrDepthLevelOffset(ivec2 extent, int level)
{
    // 2×2 层占左半，4×4 层占右上，8×8 与 16×16 排在右下。
    if (level == 1) return ivec2(0);
    ivec2 offset = ivec2(SsrDepthLevelSize(extent, 1).x, 0);
    if (level >= 3) offset.y = SsrDepthLevelSize(extent, 2).y;
    if (level >= 4) offset.x += SsrDepthLevelSize(extent, 3).x;
    return offset;
}

#endif
