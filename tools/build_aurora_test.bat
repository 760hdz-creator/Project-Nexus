@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set PATH=C:\Program Files\LLVM\bin;%PATH%
cd /d "%~dp0..\external\aurora"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo "-DCMAKE_CXX_FLAGS_RELWITHDEBINFO=/O2 /Zi" "-DCMAKE_C_FLAGS_RELWITHDEBINFO=/O2 /Zi" -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DAURORA_RVL=ON -DAURORA_ENABLE_DVD=OFF -DAURORA_ENABLE_CARD=OFF -DAURORA_ENABLE_THP=OFF -DAURORA_ENABLE_EXAMPLES=OFF -DAURORA_ENABLE_TESTS=OFF -DAURORA_DAWN_PROVIDER=package -DAURORA_SDL3_PROVIDER=package || exit /b 1
cmake --build build --config RelWithDebInfo || exit /b 1
