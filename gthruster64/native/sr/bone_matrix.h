// A bone matrix as the engine passes it (matrix3x4_t): three rows of a rotation and a translation.
#pragma once

namespace sr {

struct BoneMatrix {
    float m[3][4];
};

}   // namespace sr
