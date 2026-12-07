@echo off
setlocal
echo =================================================================
echo  Building CS2 Reconstructed Game ^& Sandbox (C++20 + DX11 + D2D)
echo =================================================================

where cl.exe >nul 2>&1
if %ERRORLEVEL% neq 0 (
    if defined VCVARS64 (
        call "%VCVARS64%" >nul 2>&1
    ) else if exist "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
    ) else (
        call vcvars64.bat >nul 2>&1
    )
)

cl.exe /nologo /std:c++20 /EHsc /W4 /WX /O2 /I.. main.cpp ..\game\panorama\panorama_engine.cpp ..\game\client\movement.cpp ..\game\client\viewmatrix.cpp ..\game\client\subtick_prediction.cpp ..\game\client\weapon_accuracy.cpp ..\game\client\damage_prediction.cpp ..\game\client\camera_services.cpp ..\game\client\weapon_services.cpp ..\game\client\bone_setup.cpp ..\game\client\inventory_schema.cpp ..\game\animationsystem\two_bone_ik.cpp ..\game\animationsystem\animgraph_blender.cpp ..\game\engine2\game_events.cpp ..\game\engine2\cvar_engine.cpp ..\game\server\bullet_penetration.cpp ..\game\server\hit_registration_damage.cpp ..\game\server\lagcompensation.cpp ..\game\resourcesystem\kv3_parser.cpp ..\game\particles\particle_system.cpp ..\game\particles\particle_operators.cpp ..\game\soundsystem\sound_ops.cpp ..\game\soundsystem\steamaudio_occlusion.cpp ..\game\vphysics2\rubikon_collision.cpp ..\game\scenesystem\shadow_atlas.cpp ..\game\scenesystem\scene_system.cpp ..\game\worldrenderer\worldrenderer.cpp ..\game\rendersystemdx11\rendersystemdx11.cpp ..\game\vfx_dx11\vfx_dx11.cpp ..\game\meshsystem\meshsystem.cpp ..\game\materialsystem2\material_system2.cpp /link user32.lib gdi32.lib winmm.lib d2d1.lib dwrite.lib d3d11.lib dxgi.lib d3dcompiler.lib /OUT:cs2_sandbox.exe
if %ERRORLEVEL% equ 0 (
    del *.obj >nul 2>&1
    echo [OK] Built cs2_sandbox.exe
) else (
    echo [FAIL] Build failed with error %ERRORLEVEL%.
    exit /b %ERRORLEVEL%
)
