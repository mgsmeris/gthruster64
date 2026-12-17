// Vertex layout of one vertex format: where each element sits in a vertex and how big a vertex is.
// Written from GMod x64's shaderapidx9 ComputeVertexDesc (rva 0x5A60) as recorded in gmod-structs.md §1-2;
// the public SDK declares VertexDesc_t (materialsystem/imesh.h) but not this function.
//
// Element order in a vertex: position, wrinkle, bone weights, bone matrix index, normal, color,
// specular, texture coordinates 0-7, tangent S, tangent T, user data. A missing element points at a
// small static buffer and has size 0, so builder code that writes through it never faults. A vertex
// over 16 bytes is rounded up to 16 unless VERTEX_FORMAT_USE_EXACT_FORMAT is set, and every present
// element's size is the whole vertex (the builders advance each pointer by it).
#pragma once
#include "materialsystem/imesh.h"

namespace sa12
{
inline int ComputeVertexDesc(unsigned char* buffer, VertexFormat_t format, VertexDesc_t& desc)
{
    alignas(16) static unsigned char s_dummy[64];
    const uint64_t f = uint64_t(format);
    const bool compressed = (f & 0x400) != 0;          // VERTEX_FORMAT_COMPRESSED
    int offset = 0;
    int* sizes[20]; int nSizes = 0;
    auto place = [&](bool present, int bytes, int& size, auto& ptr)
    {
        using P = std::remove_reference_t<decltype(ptr)>;
        if (present && bytes > 0)
        {
            ptr = reinterpret_cast<P>(buffer + offset);
            offset += bytes;
            sizes[nSizes++] = &size;
        }
        else
        {
            ptr = reinterpret_cast<P>(s_dummy);
            size = 0;
        }
    };

    desc.m_CompressionType = compressed ? VERTEX_COMPRESSION_ON : VERTEX_COMPRESSION_NONE;
    desc.m_NumBoneWeights = int((f >> 11) & 7);
    place((f & 0x1) != 0, 12, desc.m_VertexSize_Position, desc.m_pPosition);
    place((f & 0x40) != 0, 4, desc.m_VertexSize_Wrinkle, desc.m_pWrinkle);
    const bool bones = (f & 0x80) != 0;                // VERTEX_BONE_INDEX: always two weights
    place(bones, compressed ? 4 : 8, desc.m_VertexSize_BoneWeight, desc.m_pBoneWeight);
    place(bones, 4, desc.m_VertexSize_BoneMatrixIndex, desc.m_pBoneMatrixIndex);
    place((f & 0x2) != 0, compressed ? 4 : 12, desc.m_VertexSize_Normal, desc.m_pNormal);
    place((f & 0x4) != 0, 4, desc.m_VertexSize_Color, desc.m_pColor);
    place((f & 0x8) != 0, 4, desc.m_VertexSize_Specular, desc.m_pSpecular);
    for (int i = 0; i < VERTEX_MAX_TEXTURE_COORDINATES; i++)
    {
        const int n = int((f >> (17 + 3 * i)) & 7);
        place(n != 0, 4 * n, desc.m_VertexSize_TexCoord[i], desc.m_pTexCoord[i]);
    }
    place((f & 0x10) != 0, 12, desc.m_VertexSize_TangentS, desc.m_pTangentS);
    place((f & 0x20) != 0, 12, desc.m_VertexSize_TangentT, desc.m_pTangentT);
    const int user = int((f >> 14) & 7);               // compressed USERDATA4 rides in the normal
    place(user != 0, (compressed && user == 4) ? 0 : 4 * user, desc.m_VertexSize_UserData, desc.m_pUserData);

    if (!(f & 0x200) && offset > 16) offset = (offset + 15) & ~15;
    desc.m_ActualVertexSize = offset;
    for (int i = 0; i < nSizes; i++) *sizes[i] = offset;
    return offset;
}
}
using sa12::ComputeVertexDesc;
