#pragma once
// Copies a list of GS memory pages of every plane in one compute dispatch. As separate buffer copies (one
// per page run and plane) the GPU went idle between them, 2-3 ms per frame at 4K.
namespace gsgpu
{
    // Binding 0: GS memory (all planes); binding 3: destination, same layout; binding 1: the page numbers.
    // Dispatch (8, pages, planes).
    inline constexpr const char *kPageCopyShader = R"GLSL(#version 450 core
layout(local_size_x = 256) in;
layout(std430, binding = 0) readonly restrict buffer Source { uint src[]; };
layout(std430, binding = 3) writeonly restrict buffer Destination { uint dst[]; };
layout(std430, binding = 1) readonly restrict buffer Pages { uint pages[]; };
void main()
{
    uint word = gl_WorkGroupID.z * 1048576u + pages[gl_WorkGroupID.y] * 2048u + gl_GlobalInvocationID.x;
    dst[word] = src[word];
}
)GLSL";
}
