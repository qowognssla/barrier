@echo off
REM Open a Visual Studio x64 developer command prompt, then you can run
REM clean_build.bat. Tries VS2022 first, then VS2019, across the common
REM editions. If your install lives elsewhere, just launch the
REM "x64 Native Tools Command Prompt for VS <year>" from the Start menu instead.

for %%E in (Community Professional Enterprise BuildTools) do (
    if exist "C:\Program Files\Microsoft Visual Studio\2022\%%E\Common7\Tools\VsDevCmd.bat" (
        %comspec% /k "C:\Program Files\Microsoft Visual Studio\2022\%%E\Common7\Tools\VsDevCmd.bat" -arch=x64
        exit /b 0
    )
)
for %%E in (Community Professional Enterprise BuildTools) do (
    if exist "C:\Program Files (x86)\Microsoft Visual Studio\2019\%%E\Common7\Tools\VsDevCmd.bat" (
        %comspec% /k "C:\Program Files (x86)\Microsoft Visual Studio\2019\%%E\Common7\Tools\VsDevCmd.bat" -arch=x64
        exit /b 0
    )
)
echo Could not find a Visual Studio 2022/2019 developer prompt.
echo Launch the "x64 Native Tools Command Prompt for VS" from the Start menu,
echo then run clean_build.bat from there.
