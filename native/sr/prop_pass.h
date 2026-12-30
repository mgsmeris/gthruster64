// The way gthruster64-ingame.dll's static prop pass (propdraw.h) draws through our studiorender.dll: it asks which props are hidden
// before it does any work for them, and draws the others. Game thread only.
#pragma once

namespace sr {

class PropPass {
public:
    // The "VStudioRender025" object the pass draws through: the caller compares it with the engine's.
    virtual void* studioRender() = 0;
    // False while the renderer is not connected; the other calls are then not allowed.
    virtual bool ready() = 0;
    // The draws between begin and end are one pass over static props: what the first bind of a material finds out holds for the others.
    virtual void begin() = 0;
    virtual void end() = 0;
    // Whether the prop is wholly behind the world. `hardware` is its studiohwdata_t, `modelToWorld` a matrix3x4_t.
    virtual bool hidden(const void* hardware, const float* modelToWorld) = 0;
    // Whether the material overrides of the renderer apply now; the questions below are about the models' own materials.
    virtual bool overridden() = 0;
    enum class Proxies {
        None,
        Repeatable,   // once in a pass is as good as for every prop: they take the time and the material's variables alone
        Counted,      // they may be Lua: stock's calls have to be made for every prop, in stock's order
    };
    virtual Proxies proxiesOf(const void* hardware) = 0;
    // Whether a draw of the model without a colour would change nothing in the materials it uses with that skin.
    virtual bool holdsWhite(const void* hardware, int skin) = 0;
    // For a prop that is not drawn: leaves in its materials what the draw would.
    virtual void passBy(const void* info, const float* modelToWorld, int flags) = 0;
    // DrawModelStaticProp for a prop hidden() said no to; one that is known to be hidden by now is only passed by. `info` is a DrawModelInfo_t.
    virtual void draw(const void* info, const float* modelToWorld, int flags) = 0;

protected:
    ~PropPass() = default;
};

using GetPropPassFn = PropPass* (*)();
inline constexpr char kGetPropPassExport[] = "G64StudioPropPass3";

}   // namespace sr
