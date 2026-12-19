// IMatRenderContext as GMod's x64 materialsystem.dll lays it out: the game DLLs we do not replace (client.dll, engine.dll,
// vguimatsurface.dll) call it through this vtable, so the order and signatures are forced by them. It is the SDK 2013
// interface without IRefCounted (slots 0 and 1 do not exist in GMod), without AsyncCreateTextureFromRenderTarget, and with
// five GMod-only slots at the end (docs/gmod-materialsystem.md section 5): 199 slots, 0..198. The class-internal slots of
// CMatRenderContext after 198 are called only inside the material system and are not part of this interface.
// The SDK's types are used for everything but IMaterial and ITexture, which are the ones of this folder.
// The overloads stay in SDK declaration order; MSVC lays each overload group out reversed, as the stock CMatRenderContext
// vtable (RVA 0xB5190) shows: slot 21 is LoadMatrix(matrix3x4_t), slot 103 the six-argument PushRenderTargetAndViewport
// and slot 106 the one without arguments. The numbers in the comments are the slots, not the declaration order.
#pragma once
#include <cstdarg>

#include "materialsystem/imaterialsystem.h"

#include "imaterial.h"

namespace g64ms {

class IMatRenderContext {
public:
    virtual void BeginRender() = 0;   // 0
    virtual void EndRender() = 0;   // 1
    virtual void Flush( bool flushHardware = false) = 0;   // 2
    virtual void BindLocalCubemap( ITexture *pTexture) = 0;   // 3
    virtual void SetRenderTarget( ITexture *pTexture) = 0;   // 4
    virtual ITexture * GetRenderTarget( void) = 0;   // 5
    virtual void GetRenderTargetDimensions( int &width, int &height) const = 0;   // 6
    virtual void Bind( IMaterial *material, void *proxyData = 0) = 0;   // 7
    virtual void BindLightmapPage( int lightmapPageID) = 0;   // 8
    virtual void DepthRange( float zNear, float zFar) = 0;   // 9
    virtual void ClearBuffers( bool bClearColor, bool bClearDepth, bool bClearStencil = false) = 0;   // 10
    virtual void ReadPixels( int x, int y, int width, int height, unsigned char *data, ImageFormat dstFormat) = 0;   // 11
    virtual void SetAmbientLight( float r, float g, float b) = 0;   // 12
    virtual void SetLight( int lightNum, const LightDesc_t& desc) = 0;   // 13
    virtual void SetAmbientLightCube( Vector4D cube[6]) = 0;   // 14
    virtual void CopyRenderTargetToTexture( ITexture *pTexture) = 0;   // 15
    virtual void SetFrameBufferCopyTexture( ITexture *pTexture, int textureIndex = 0) = 0;   // 16
    virtual ITexture *GetFrameBufferCopyTexture( int textureIndex) = 0;   // 17
    virtual void MatrixMode( MaterialMatrixMode_t matrixMode) = 0;   // 18
    virtual void PushMatrix( void) = 0;   // 19
    virtual void PopMatrix( void) = 0;   // 20
    virtual void LoadMatrix( ::VMatrix const& matrix) = 0;   // 22
    virtual void LoadMatrix( matrix3x4_t const& matrix) = 0;   // 21
    virtual void MultMatrix( ::VMatrix const& matrix) = 0;   // 24
    virtual void MultMatrix( matrix3x4_t const& matrix) = 0;   // 23
    virtual void MultMatrixLocal( ::VMatrix const& matrix) = 0;   // 26
    virtual void MultMatrixLocal( matrix3x4_t const& matrix) = 0;   // 25
    virtual void GetMatrix( MaterialMatrixMode_t matrixMode, ::VMatrix *matrix) = 0;   // 28
    virtual void GetMatrix( MaterialMatrixMode_t matrixMode, matrix3x4_t *matrix) = 0;   // 27
    virtual void LoadIdentity( void) = 0;   // 29
    virtual void Ortho( double left, double top, double right, double bottom, double zNear, double zFar) = 0;   // 30
    virtual void PerspectiveX( double fovx, double aspect, double zNear, double zFar) = 0;   // 31
    virtual void PickMatrix( int x, int y, int width, int height) = 0;   // 32
    virtual void Rotate( float angle, float x, float y, float z) = 0;   // 33
    virtual void Translate( float x, float y, float z) = 0;   // 34
    virtual void Scale( float x, float y, float z) = 0;   // 35
    virtual void Viewport( int x, int y, int width, int height) = 0;   // 36
    virtual void GetViewport( int& x, int& y, int& width, int& height) const = 0;   // 37
    virtual void CullMode( MaterialCullMode_t cullMode) = 0;   // 38
    virtual void SetHeightClipMode( MaterialHeightClipMode_t nHeightClipMode) = 0;   // 39
    virtual void SetHeightClipZ( float z) = 0;   // 40
    virtual void FogMode( MaterialFogMode_t fogMode) = 0;   // 41
    virtual void FogStart( float fStart) = 0;   // 42
    virtual void FogEnd( float fEnd) = 0;   // 43
    virtual void SetFogZ( float fogZ) = 0;   // 44
    virtual MaterialFogMode_t GetFogMode( void) = 0;   // 45
    virtual void FogColor3f( float r, float g, float b) = 0;   // 46
    virtual void FogColor3fv( float const* rgb) = 0;   // 47
    virtual void FogColor3ub( unsigned char r, unsigned char g, unsigned char b) = 0;   // 48
    virtual void FogColor3ubv( unsigned char const* rgb) = 0;   // 49
    virtual void GetFogColor( unsigned char *rgb) = 0;   // 50
    virtual void SetNumBoneWeights( int numBones) = 0;   // 51
    virtual IMesh* CreateStaticMesh( VertexFormat_t fmt, const char *pTextureBudgetGroup, IMaterial * pMaterial = nullptr) = 0;   // 52
    virtual void DestroyStaticMesh( IMesh* mesh) = 0;   // 53
    virtual IMesh* GetDynamicMesh( bool buffered = true, IMesh* pVertexOverride = 0, IMesh* pIndexOverride = 0, IMaterial *pAutoBind = 0) = 0;   // 54
    virtual IVertexBuffer *CreateStaticVertexBuffer( VertexFormat_t fmt, int nVertexCount, const char *pTextureBudgetGroup) = 0;   // 55
    virtual IIndexBuffer *CreateStaticIndexBuffer( MaterialIndexFormat_t fmt, int nIndexCount, const char *pTextureBudgetGroup) = 0;   // 56
    virtual void DestroyVertexBuffer( IVertexBuffer *) = 0;   // 57
    virtual void DestroyIndexBuffer( IIndexBuffer *) = 0;   // 58
    virtual IVertexBuffer *GetDynamicVertexBuffer( int streamID, VertexFormat_t vertexFormat, bool bBuffered = true) = 0;   // 59
    virtual IIndexBuffer *GetDynamicIndexBuffer( MaterialIndexFormat_t fmt, bool bBuffered = true) = 0;   // 60
    virtual void BindVertexBuffer( int streamID, IVertexBuffer *pVertexBuffer, int nOffsetInBytes, int nFirstVertex, int nVertexCount, VertexFormat_t fmt, int nRepetitions = 1) = 0;   // 61
    virtual void BindIndexBuffer( IIndexBuffer *pIndexBuffer, int nOffsetInBytes) = 0;   // 62
    virtual void Draw( MaterialPrimitiveType_t primitiveType, int firstIndex, int numIndices) = 0;   // 63
    virtual int SelectionMode( bool selectionMode) = 0;   // 64
    virtual void SelectionBuffer( unsigned int* pBuffer, int size) = 0;   // 65
    virtual void ClearSelectionNames() = 0;   // 66
    virtual void LoadSelectionName( int name) = 0;   // 67
    virtual void PushSelectionName( int name) = 0;   // 68
    virtual void PopSelectionName() = 0;   // 69
    virtual void ClearColor3ub( unsigned char r, unsigned char g, unsigned char b) = 0;   // 70
    virtual void ClearColor4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a) = 0;   // 71
    virtual void OverrideDepthEnable( bool bEnable, bool bDepthEnable) = 0;   // 72
    virtual void DrawScreenSpaceQuad( IMaterial* pMaterial) = 0;   // 73
    virtual void SyncToken( const char *pToken) = 0;   // 74
    virtual float ComputePixelWidthOfSphere( const Vector& origin, float flRadius) = 0;   // 75
    virtual OcclusionQueryObjectHandle_t CreateOcclusionQueryObject( void) = 0;   // 76
    virtual void DestroyOcclusionQueryObject( OcclusionQueryObjectHandle_t) = 0;   // 77
    virtual void BeginOcclusionQueryDrawing( OcclusionQueryObjectHandle_t) = 0;   // 78
    virtual void EndOcclusionQueryDrawing( OcclusionQueryObjectHandle_t) = 0;   // 79
    virtual int OcclusionQuery_GetNumPixelsRendered( OcclusionQueryObjectHandle_t) = 0;   // 80
    virtual void SetFlashlightMode( bool bEnable) = 0;   // 81
    virtual void SetFlashlightState( const FlashlightState_t &state, const ::VMatrix &worldToTexture) = 0;   // 82
    virtual MaterialHeightClipMode_t GetHeightClipMode() = 0;   // 83
    virtual float ComputePixelDiameterOfSphere( const Vector& vecAbsOrigin, float flRadius) = 0;   // 84
    virtual void EnableUserClipTransformOverride( bool bEnable) = 0;   // 85
    virtual void UserClipTransform( const ::VMatrix &worldToView) = 0;   // 86
    virtual bool GetFlashlightMode() const = 0;   // 87
    virtual void ResetOcclusionQueryObject( OcclusionQueryObjectHandle_t) = 0;   // 88
    virtual void Unused3() = 0;   // 89
    virtual IMorph *CreateMorph( MorphFormat_t format, const char *pDebugName) = 0;   // 90
    virtual void DestroyMorph( IMorph *pMorph) = 0;   // 91
    virtual void BindMorph( IMorph *pMorph) = 0;   // 92
    virtual void SetFlexWeights( int nFirstWeight, int nCount, const MorphWeight_t* pWeights) = 0;   // 93
    virtual void Unused4() = 0;   // 94
    virtual void Unused5() = 0;   // 95
    virtual void Unused6() = 0;   // 96
    virtual void Unused7() = 0;   // 97
    virtual void Unused8() = 0;   // 98
    virtual void ReadPixelsAndStretch( Rect_t *pSrcRect, Rect_t *pDstRect, unsigned char *pBuffer, ImageFormat dstFormat, int nDstStride) = 0;   // 99
    virtual void GetWindowSize( int &width, int &height) const = 0;   // 100
    virtual void DrawScreenSpaceRectangle( IMaterial *pMaterial, int destx, int desty, int width, int height, float src_texture_x0, float src_texture_y0, float src_texture_x1, float src_texture_y1, int src_texture_width, int src_texture_height, void *pClientRenderable = nullptr, int nXDice = 1, int nYDice = 1) = 0;   // 101
    virtual void LoadBoneMatrix( int boneIndex, const matrix3x4_t& matrix) = 0;   // 102
    virtual void PushRenderTargetAndViewport() = 0;   // 106
    virtual void PushRenderTargetAndViewport( ITexture *pTexture) = 0;   // 105
    virtual void PushRenderTargetAndViewport( ITexture *pTexture, int nViewX, int nViewY, int nViewW, int nViewH) = 0;   // 104
    virtual void PushRenderTargetAndViewport( ITexture *pTexture, ITexture *pDepthTexture, int nViewX, int nViewY, int nViewW, int nViewH) = 0;   // 103
    virtual void PopRenderTargetAndViewport( void) = 0;   // 107
    virtual void BindLightmapTexture( ITexture *pLightmapTexture) = 0;   // 108
    virtual void CopyRenderTargetToTextureEx( ITexture *pTexture, int nRenderTargetID, Rect_t *pSrcRect, Rect_t *pDstRect = nullptr) = 0;   // 109
    virtual void CopyTextureToRenderTargetEx( int nRenderTargetID, ITexture *pTexture, Rect_t *pSrcRect, Rect_t *pDstRect = nullptr) = 0;   // 110
    virtual void PerspectiveOffCenterX( double fovx, double aspect, double zNear, double zFar, double bottom, double top, double left, double right) = 0;   // 111
    virtual void SetFloatRenderingParameter(int parm_number, float value) = 0;   // 112
    virtual void SetIntRenderingParameter(int parm_number, int value) = 0;   // 113
    virtual void SetVectorRenderingParameter(int parm_number, Vector const &value) = 0;   // 114
    virtual void SetStencilEnable(bool onoff) = 0;   // 115
    virtual void SetStencilFailOperation(StencilOperation_t op) = 0;   // 116
    virtual void SetStencilZFailOperation(StencilOperation_t op) = 0;   // 117
    virtual void SetStencilPassOperation(StencilOperation_t op) = 0;   // 118
    virtual void SetStencilCompareFunction(StencilComparisonFunction_t cmpfn) = 0;   // 119
    virtual void SetStencilReferenceValue(int ref) = 0;   // 120
    virtual void SetStencilTestMask(uint32 msk) = 0;   // 121
    virtual void SetStencilWriteMask(uint32 msk) = 0;   // 122
    virtual void ClearStencilBufferRectangle(int xmin, int ymin, int xmax, int ymax,int value) = 0;   // 123
    virtual void SetRenderTargetEx( int nRenderTargetID, ITexture *pTexture) = 0;   // 124
    virtual void PushCustomClipPlane( const float *pPlane) = 0;   // 125
    virtual void PopCustomClipPlane( void) = 0;   // 126
    virtual void GetMaxToRender( IMesh *pMesh, bool bMaxUntilFlush, int *pMaxVerts, int *pMaxIndices) = 0;   // 127
    virtual int GetMaxVerticesToRender( IMaterial *pMaterial) = 0;   // 128
    virtual int GetMaxIndicesToRender() = 0;   // 129
    virtual void DisableAllLocalLights() = 0;   // 130
    virtual int CompareMaterialCombos( IMaterial *pMaterial1, IMaterial *pMaterial2, int lightMapID1, int lightMapID2) = 0;   // 131
    virtual IMesh *GetFlexMesh() = 0;   // 132
    virtual void SetFlashlightStateEx( const FlashlightState_t &state, const ::VMatrix &worldToTexture, ITexture *pFlashlightDepthTexture) = 0;   // 133
    virtual ITexture *GetLocalCubemap() = 0;   // 134
    virtual void ClearBuffersObeyStencil( bool bClearColor, bool bClearDepth) = 0;   // 135
    virtual bool EnableClipping( bool bEnable) = 0;   // 136
    virtual void GetFogDistances( float *fStart, float *fEnd, float *fFogZ) = 0;   // 137
    virtual void BeginPIXEvent( unsigned long color, const char *szName) = 0;   // 138
    virtual void EndPIXEvent() = 0;   // 139
    virtual void SetPIXMarker( unsigned long color, const char *szName) = 0;   // 140
    virtual void BeginBatch( IMesh* pIndices) = 0;   // 141
    virtual void BindBatch( IMesh* pVertices, IMaterial *pAutoBind = nullptr) = 0;   // 142
    virtual void DrawBatch(int firstIndex, int numIndices) = 0;   // 143
    virtual void EndBatch() = 0;   // 144
    virtual ICallQueue *GetCallQueue() = 0;   // 145
    virtual void GetWorldSpaceCameraPosition( Vector *pCameraPos) = 0;   // 146
    virtual void GetWorldSpaceCameraVectors( Vector *pVecForward, Vector *pVecRight, Vector *pVecUp) = 0;   // 147
    virtual void ResetToneMappingScale( float monoscale) = 0;   // 148
    virtual void SetGoalToneMappingScale( float monoscale) = 0;   // 149
    virtual void TurnOnToneMapping() = 0;   // 150
    virtual void SetToneMappingScaleLinear( const Vector &scale) = 0;   // 151
    virtual Vector GetToneMappingScaleLinear( void) = 0;   // 152
    virtual void SetShadowDepthBiasFactors( float fSlopeScaleDepthBias, float fDepthBias) = 0;   // 153
    virtual void PerformFullScreenStencilOperation( void) = 0;   // 154
    virtual void SetLightingOrigin( Vector vLightingOrigin) = 0;   // 155
    virtual void SetScissorRect( const int nLeft, const int nTop, const int nRight, const int nBottom, const bool bEnableScissor) = 0;   // 156
    virtual void BeginMorphAccumulation() = 0;   // 157
    virtual void EndMorphAccumulation() = 0;   // 158
    virtual void AccumulateMorph( IMorph* pMorph, int nMorphCount, const MorphWeight_t* pWeights) = 0;   // 159
    virtual void PushDeformation( DeformationBase_t const *Deformation) = 0;   // 160
    virtual void PopDeformation() = 0;   // 161
    virtual int GetNumActiveDeformations() const = 0;   // 162
    virtual bool GetMorphAccumulatorTexCoord( Vector2D *pTexCoord, IMorph *pMorph, int nVertex) = 0;   // 163
    virtual IMesh* GetDynamicMeshEx( VertexFormat_t vertexFormat, bool bBuffered = true, IMesh* pVertexOverride = 0, IMesh* pIndexOverride = 0, IMaterial *pAutoBind = 0) = 0;   // 164
    virtual void FogMaxDensity( float flMaxDensity) = 0;   // 165
    virtual IMaterial *GetCurrentMaterial() = 0;   // 166
    virtual int GetCurrentNumBones() const = 0;   // 167
    virtual void *GetCurrentProxy() = 0;   // 168
    virtual void EnableColorCorrection( bool bEnable) = 0;   // 169
    virtual ColorCorrectionHandle_t AddLookup( const char *pName) = 0;   // 170
    virtual bool RemoveLookup( ColorCorrectionHandle_t handle) = 0;   // 171
    virtual void LockLookup( ColorCorrectionHandle_t handle) = 0;   // 172
    virtual void LoadLookup( ColorCorrectionHandle_t handle, const char *pLookupName) = 0;   // 173
    virtual void UnlockLookup( ColorCorrectionHandle_t handle) = 0;   // 174
    virtual void SetLookupWeight( ColorCorrectionHandle_t handle, float flWeight) = 0;   // 175
    virtual void ResetLookupWeights() = 0;   // 176
    virtual void SetResetable( ColorCorrectionHandle_t handle, bool bResetable) = 0;   // 177
    virtual void SetFullScreenDepthTextureValidityFlag( bool bIsValid) = 0;   // 178
    virtual void SetNonInteractivePacifierTexture( ITexture *pTexture, float flNormalizedX, float flNormalizedY, float flNormalizedSize) = 0;   // 179
    virtual void SetNonInteractiveTempFullscreenBuffer( ITexture *pTexture, MaterialNonInteractiveMode_t mode) = 0;   // 180
    virtual void EnableNonInteractiveMode( MaterialNonInteractiveMode_t mode) = 0;   // 181
    virtual void RefreshFrontBufferNonInteractive() = 0;   // 182
    virtual void * LockRenderData( int nSizeInBytes) = 0;   // 183
    virtual void UnlockRenderData( void *pData) = 0;   // 184
    virtual void AddRefRenderData() = 0;   // 185
    virtual void ReleaseRenderData() = 0;   // 186
    virtual bool IsRenderData( const void *pData) const = 0;   // 187
    virtual void PrintfVA( char *fmt, va_list vargs) = 0;   // 188
    virtual void Printf( const char *fmt, ...) = 0;   // 189
    virtual float Knob( char *knobname, float *setvalue = nullptr) = 0;   // 190
    virtual void OverrideAlphaWriteEnable( bool bEnable, bool bAlphaWriteEnable) = 0;   // 191
    virtual void OverrideColorWriteEnable( bool bOverrideEnable, bool bColorWriteEnable) = 0;   // 192
    virtual void ClearBuffersObeyStencilEx( bool bClearColor, bool bClearAlpha, bool bClearDepth) = 0;   // 193
    virtual void OverrideTextureFilter(bool minFilter, int filter) = 0;   // 194
    virtual void Unidentified195() = 0;   // 195
    virtual void OverrideBlend(bool enable, bool separate, int source, int destination, int operation) = 0;   // 196
    virtual void OverrideBlendAlpha(bool enable, bool separate, int source, int destination, int operation) = 0;   // 197
    virtual float GetFogMaxDensity() = 0;   // 198
};

}   // namespace g64ms
