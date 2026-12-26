// Names of events and of Lua functions that the engine calls (from lua_shared.dll and client.dll): constants of the game, so
// a row may show them at once (luacost.cpp, MayKeep).
#pragma once
#include <algorithm>
#include <string_view>

namespace luacost
{
constexpr std::string_view EngineNames[] = {
    "AcceptInput", "ActionSignal", "AdjustMouseSensitivity", "AllowInput", "AllowPlayerPickup", "AmmoPickup", "AnimationThink", "ApplySchemeSettings",
    "BehaveUpdate", "Blocked", "BodyUpdate", "CalcMainActivity", "CalcView", "CalcViewModelView", "CalcWeaponProficiency", "Call",
    "CanBePickedUpByNPCs", "CanExitVehicle", "CanPlayerEnterVehicle", "CanPlayerSuicide", "CaptureVideo", "ChatText", "ChatTextChanged",
    "CheckPassword", "ClientSignOnStateChanged", "ConsoleMessage", "CreateClientsideRagdoll", "CreateEntityRagdoll", "CreateMove",
    "CustomAmmoDisplay", "Deploy", "DoAnimationEvent", "DoClick", "DoDrawCrosshair", "DoImpactEffect", "DoPlayerDeath", "Draw", "DrawHUD",
    "DrawHUDBackground", "DrawMonitors", "DrawOverlay", "DrawPhysgunBeam", "DrawTranslucent", "DrawWeaponSelection", "DrawWorldModel",
    "DrawWorldModelTranslucent", "EndEntityDriving", "EndTouch", "EntityEmitSound", "EntityFireBullets", "EntityKeyValue",
    "EntityNetworkedVarChanged", "EntityRemoved", "EntityTakeDamage", "Equip", "EquipAmmo", "ExpressionFinished", "FindUseEntity", "FinishChat",
    "FinishMove", "FireAnimationEvent", "FreezeMovement", "GUIMouseDoublePressed", "GUIMousePressed", "GUIMouseReleased", "GetAttackSpread",
    "GetCapabilities", "GetFallDamage", "GetGameDescription", "GetMotionBlurValues", "GetNPCBulletSpread", "GetNPCBurstSettings", "GetNPCRestTimes",
    "GetPreferredCarryAngles", "GetRelationship", "GetRenderMesh", "GetShadowCastDirection", "GetTeamColor", "GetTracerOrigin", "GravGunOnDropped",
    "GravGunOnPickedUp", "GravGunPickupAllowed", "GravGunPunt", "HUDAmmoPickedUp", "HUDDrawScoreBoard", "HUDItemPickedUp", "HUDPaint",
    "HUDPaintBackground", "HUDShouldDraw", "HUDWeaponPickedUp", "HandleAnimEvent", "HandlePlayerArmorReduction", "Holster", "ImpactTrace", "Incoming",
    "Init", "InitPostEntity", "Initialize", "InputMouseApply", "IsJumpLegal", "IsValid", "ItemPickup", "KeyPress", "KeyRelease", "KeyValue", "Move",
    "NPCShoot_Primary", "NPCShoot_Secondary", "NeedsDepthPass", "NetworkEntityCreated", "NetworkIDValidated", "NotifyShouldTransmit",
    "OnAchievementAchieved", "OnActivate", "OnActiveWeaponChanged", "OnBeginLoadingDocument", "OnCallback", "OnChangeActivity", "OnChangeAddressBar",
    "OnChangeTargetURL", "OnChangeTitle", "OnChatTab", "OnChildAdded", "OnChildRemoved", "OnChildViewCreated", "OnClientLuaError",
    "OnCloseCaptionEmit", "OnCondition", "OnContact", "OnCrazyPhysics", "OnCursorEntered", "OnCursorExited", "OnCursorMoved", "OnDamagedByExplosion",
    "OnDeactivate", "OnDeletion", "OnDocumentReady", "OnDrop", "OnEntityCreated", "OnEntitySight", "OnEntitySightLost", "OnEntityWaterLevelChanged",
    "OnFinishLoadingDocument", "OnFocusChanged", "OnGetFocus", "OnIgnite", "OnInjured", "OnKeyCodePressed", "OnKeyCodeReleased", "OnKeyCodeTyped",
    "OnKilled", "OnLandOnGround", "OnLeaveGround", "OnLoseFocus", "OnMousePressed", "OnMouseReleased", "OnMouseWheeled", "OnMovementComplete",
    "OnMovementFailed", "OnNPCDropItem", "OnNPCKilled", "OnNavAreaChanged", "OnOtherKilled", "OnPauseMenuShow", "OnPhysgunFreeze", "OnPhysgunPickup",
    "OnPhysgunReload", "OnPlayerChat", "OnPlayerHitGround", "OnPlayerJump", "OnPlayerPhysicsDrop", "OnPlayerPhysicsPickup", "OnRemove",
    "OnScreenSizeChanged", "OnSizeChanged", "OnStateChange", "OnStuck", "OnTakeDamage", "OnTaskFailed", "OnTextChanged", "OnTextClicked",
    "OnTraceAttack", "OnUnStuck", "OnViewModelChanged", "OverrideMove", "OverrideMoveFacing", "Paint", "PaintOver", "PassesDamageFilter",
    "PassesFilter", "PassesTriggerFilters", "PerformLayout", "PhysgunDrop", "PhysgunPickup", "PhysicsCollide", "PhysicsSimulate", "PhysicsUpdate",
    "PlayerAmmoChanged", "PlayerAuthed", "PlayerBindPress", "PlayerButtonDown", "PlayerButtonUp", "PlayerCanHearPlayersVoice", "PlayerCanPickupItem",
    "PlayerCanPickupWeapon", "PlayerCanSeePlayersChat", "PlayerChangedTeam", "PlayerClassChanged", "PlayerConnect", "PlayerDeath", "PlayerDeathSound",
    "PlayerDeathThink", "PlayerDisconnected", "PlayerDriveAnimate", "PlayerDroppedWeapon", "PlayerEndVoice", "PlayerEnteredVehicle",
    "PlayerFireAnimationEvent", "PlayerFootstep", "PlayerHandleAnimEvent", "PlayerHurt", "PlayerInitialSpawn", "PlayerLeaveVehicle", "PlayerNoClip",
    "PlayerPostThink", "PlayerSay", "PlayerSelectSpawn", "PlayerShouldTakeDamage", "PlayerShouldTaunt", "PlayerSilentDeath", "PlayerSpawn",
    "PlayerSpray", "PlayerStartTaunt", "PlayerStartVoice", "PlayerStepSoundTime", "PlayerSwitchFlashlight", "PlayerSwitchWeapon", "PlayerTick",
    "PlayerTraceAttack", "PlayerUse", "PostCleanupMap", "PostDraw2DSkyBox", "PostDrawEffects", "PostDrawHUD", "PostDrawOpaqueRenderables",
    "PostDrawSkyBox", "PostDrawTranslucentRenderables", "PostDrawViewModel", "PostEntityFireBullets", "PostEntityTakeDamage", "PostPlayerDeath",
    "PostPlayerDraw", "PostRender", "PostRenderVGUI", "PreCleanupMap", "PreDrawEffects", "PreDrawHUD", "PreDrawOpaqueRenderables", "PreDrawSkyBox",
    "PreDrawTranslucentRenderables", "PreDrawViewModel", "PreDrawViewModels", "PrePlayerDraw", "PreRender", "PreventScreenClicks", "PrimaryAttack",
    "PropBreak", "Reload", "Render", "RenderScene", "RenderScreen", "RenderScreenspaceEffects", "ResolveCustomFlyCollision", "ResourceLoaded",
    "Restored", "Run", "RunAI", "RunEngineTask", "Saved", "ScaleNPCDamage", "ScalePlayerDamage", "ScoreboardHide", "ScoreboardShow",
    "SecondaryAttack", "SetWeaponHoldType", "SetupMove", "SetupPlayerVisibility", "SetupSkyboxFog", "SetupWorldFog", "ShouldCollide",
    "ShouldDrawLocalPlayer", "ShouldDrawViewModel", "ShouldDropOnDie", "ShowHelp", "ShowSpare1", "ShowSpare2", "ShowTeam", "ShutDown",
    "SpawniconGenerated", "StartChat", "StartCommand", "StartEngineSchedule", "StartEngineTask", "StartEntityDriving", "StartTouch", "TestCollision",
    "TestHover", "Think", "Tick", "Touch", "TranslateActivity", "TranslateFOV", "TranslateNavGoal", "TranslateSchedule", "UpdateAnimation",
    "UpdateTransmitState", "Use", "VGUIMousePressAllowed", "VGUIMousePressed", "VehicleMove", "ViewModelDrawn", "ViewPunch", "WeaponEquip",
    "WeaponPickup",
};
static_assert(std::ranges::is_sorted(EngineNames));

inline bool IsEngineName(std::string_view name) { return std::ranges::binary_search(EngineNames, name); }
}
