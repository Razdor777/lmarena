# Сборка Solstice (Windows / MSVC x64) одной командой.
#
#   .\build.ps1
#   .\build.ps1 -Config Debug
#   .\build.ps1 -McMods "C:\Games\Minecraft\mods"
#
# Требования и подробности: docs\BUILD_RU.md

param(
    [string]$Config   = "Release",
    [string]$BuildDir = "build",
    [string]$McMods   = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Definition
Push-Location $root

function Need($name, $hint) {
    if (-not (Get-Command $name -ErrorAction SilentlyContinue)) {
        Write-Host "Не найден '$name'. $hint" -ForegroundColor Red
        Pop-Location
        exit 1
    }
}

Need "cmake" "Поставьте CMake >= 3.28 и добавьте в PATH."
Need "git"   "Поставьте Git (нужен CPM, чтобы скачать зависимости)."

# CMakeLists.txt требует ld из MSYS2 (упаковка ресурсов через ld -r -b binary).
if (-not (Get-Command "ld" -ErrorAction SilentlyContinue)) {
    $msys = "C:\msys64\mingw64\bin"
    if (Test-Path (Join-Path $msys "ld.exe")) {
        $env:PATH = "$msys;$env:PATH"
        Write-Host "ld взят из $msys" -ForegroundColor DarkGray
    } else {
        Write-Host "Не найден 'ld'. Поставьте MSYS2 и выполните: pacman -S mingw-w64-x86_64-binutils" -ForegroundColor Red
        Pop-Location
        exit 1
    }
}

Write-Host "== configure ($Config) ==" -ForegroundColor Cyan
cmake -S . -B $BuildDir -G "Visual Studio 17 2022" -A x64
if ($LASTEXITCODE -ne 0) { Pop-Location; exit $LASTEXITCODE }

Write-Host "== build ($Config) ==" -ForegroundColor Cyan
cmake --build $BuildDir --config $Config --parallel
if ($LASTEXITCODE -ne 0) { Pop-Location; exit $LASTEXITCODE }

$dll = Join-Path $BuildDir "$Config\Solstice.dll"
if (-not (Test-Path $dll)) {
    Write-Host "Сборка прошла, но $dll не найден." -ForegroundColor Red
    Pop-Location
    exit 1
}

$info = Get-Item $dll
Write-Host ("Готово: {0} ({1:N0} КБ, {2})" -f $info.FullName, ($info.Length / 1KB), $info.LastWriteTime) -ForegroundColor Green

if ($McMods -ne "") {
    if (Test-Path $McMods) {
        Copy-Item $dll (Join-Path $McMods "Solstice.dll") -Force
        Write-Host "Скопировано в $McMods" -ForegroundColor Green
    } else {
        Write-Host "Папка $McMods не найдена — DLL не скопирован." -ForegroundColor Yellow
    }
}

Pop-Location
