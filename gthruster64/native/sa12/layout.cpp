#include <type_traits>
#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "IHardwareConfigInternal.h"
#include "materialsystem/idebugtextureinfo.h"
#include "materialsystem/ivballoctracker.h"
#include "materialsystem/imesh.h"
#include "sa12_stubs.h"
namespace sa12 {
void Unimplemented(int, const char*) {}
struct Api : Stub_IShaderAPI<Stub_IShaderDynamicAPI<IShaderAPI>> {};
struct Dev : Stub_IShaderDevice<> {};
struct Mgr : Stub_IShaderDeviceMgr<Stub_IAppSystem<IShaderDeviceMgr>> {};
struct Shadow : Stub_IShaderShadow<> {};
struct Hw : Stub_IHardwareConfigInternal<Stub_IMaterialSystemHardwareConfig<IHardwareConfigInternal>> {};
struct Dbg : Stub_IDebugTextureInfo<> {};
struct Mesh : Stub_IMesh<Stub_IIndexBuffer<Stub_IVertexBuffer<IMesh>>> {};
}
sa12::Api a; sa12::Dev d; sa12::Mgr m; sa12::Shadow s; sa12::Hw h; sa12::Dbg g; sa12::Mesh me;
int main() {}
