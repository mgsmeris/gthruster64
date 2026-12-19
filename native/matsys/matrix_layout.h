// The game's matrices (VMatrix, matrix3x4_t) use column vectors: v' = M v. The shader API's matrix stacks are Direct3D's, which use
// row vectors: v' = v M. The same transform is therefore the transpose in the other layout. Stock transposes each matrix before it
// reaches IShaderAPI (materialsystem.dll 0x37320, transpose at 0x697A0), and the render contexts do the same here.
#pragma once

namespace g64ms {

// from and to may not overlap
inline void transposeMatrix(const float* from, float* to) {
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column) to[column * 4 + row] = from[row * 4 + column];
}

}  // namespace g64ms
