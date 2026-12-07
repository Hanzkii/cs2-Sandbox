@echo off
setlocal
echo =================================================================
echo  Building CS2 Reconstructed Game ^& Sandbox (C++20 + DX11 + D2D)
echo =================================================================

if not defined CS2_REVERSE_DIR (
    if exist "..\game\client\movement.cpp" (
        set "CS2_REVERSE_DIR=.."
    ) else if exist "..\cs2-reverse\game\client\movement.cpp" (
        set "CS2_REVERSE_DIR=..\cs2-reverse"
    ) else if exist "..\Ghidra-test\game\client\movement.cpp" (
        set "CS2_REVERSE_DIR=..\Ghidra-test"
    ) else (
        echo [FAIL] Could not find cs2-reverse ^(missing game\^).
        echo Clone https://github.com/Hanzkii/cs2-reverse alongside cs2-Sandbox or set CS2_REVERSE_DIR.
        exit /b 1
    )
)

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

set "G=%CS2_REVERSE_DIR%\game"
cl.exe /nologo /std:c++20 /EHsc /W4 /WX /O2 /I. /I"%CS2_REVERSE_DIR%" main.cpp "%G%\panorama\panorama_engine.cpp" "%G%\client\movement.cpp" "%G%\client\viewmatrix.cpp" "%G%\client\subtick_prediction.cpp" "%G%\client\weapon_accuracy.cpp" "%G%\client\damage_prediction.cpp" "%G%\client\camera_services.cpp" "%G%\client\weapon_services.cpp" "%G%\client\bone_setup.cpp" "%G%\client\inventory_schema.cpp" "%G%\animationsystem\two_bone_ik.cpp" "%G%\animationsystem\animgraph_blender.cpp" "%G%\engine2\game_events.cpp" "%G%\engine2\cvar_engine.cpp" "%G%\server\bullet_penetration.cpp" "%G%\server\hit_registration_damage.cpp" "%G%\server\lagcompensation.cpp" "%G%\resourcesystem\kv3_parser.cpp" "%G%\particles\particle_system.cpp" "%G%\particles\particle_operators.cpp" "%G%\soundsystem\sound_ops.cpp" "%G%\soundsystem\steamaudio_occlusion.cpp" "%G%\vphysics2\rubikon_collision.cpp" "%G%\scenesystem\shadow_atlas.cpp" "%G%\scenesystem\scene_system.cpp" "%G%\worldrenderer\worldrenderer.cpp" "%G%\rendersystemdx11\rendersystemdx11.cpp" "%G%\vfx_dx11\vfx_dx11.cpp" "%G%\meshsystem\meshsystem.cpp" "%G%\materialsystem2\material_system2.cpp" /link user32.lib gdi32.lib winmm.lib d2d1.lib dwrite.lib d3d11.lib dxgi.lib d3dcompiler.lib /OUT:cs2_sandbox.exe
if %ERRORLEVEL% equ 0 (
    del *.obj >nul 2>&1
    echo [OK] Built cs2_sandbox.exe
) else (
    echo [FAIL] Build failed with error %ERRORLEVEL%.
    exit /b %ERRORLEVEL%
)
