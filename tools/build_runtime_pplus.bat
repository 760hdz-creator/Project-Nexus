@echo off
rem Project+ runtime: generated_pplus/ + assets/pplus.* (python -I tools/prelink.py ... assets/pplus.elf --overlay <pf/module>)
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set PATH=C:\Program Files\LLVM\bin;%PATH%
cd /d "%~dp0..\runtime"
cmake -S . -B build_pplus -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DPM_PPLUS=ON || exit /b 1
cmake --build build_pplus --config Release %* || exit /b 1
