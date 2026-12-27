# Сборка клиента (Windows, MSVC x64)

Готовый DLL собирается **только на Windows**: проект тянет `Windows.h`,
DirectX 11/12 (D2D1_3, D3D11on12), MSVC-специфичные `strncpy_s`/`localtime_s`,
`__fastfail`, а шейдеры компилируются `fxc.exe` из Windows SDK. На Linux/macOS
`cmake` дойдёт до первого `#include <Windows.h>` и остановится — это не ошибка
исходников.

## Что нужно один раз

| Что | Зачем | Где взять |
|---|---|---|
| Visual Studio 2022 + «Desktop development with C++» | компилятор MSVC x64, `fxc.exe` | installer Microsoft |
| CMake ≥ 3.28 | сборка | cmake.org (галочка «Add to PATH») |
| MSYS2 + `pacman -S mingw-w64-x86_64-binutils` | `ld` — им CMake упаковывает ресурсы (`ld -r -b binary`) | msys2.org |
| Git | CPM качает spdlog / glm / nlohmann_json / DirectXTK / cryptopp | git-scm.com |

Все сторонние библиотеки (spdlog, magic_enum, glm, nlohmann_json, DirectXTK,
cryptopp) качаются автоматически через CPM при первой конфигурации — интернет
нужен только на этот раз, дальше всё лежит в кеше.

## Сборка в одну команду

```powershell
.\build.ps1                      # Release в .\build
.\build.ps1 -Config Debug         # Debug (с отладочными символами)
.\build.ps1 -McMods "C:\Games\Minecraft\mods"
```

Что делает скрипт:

1. `cmake -S . -B build -G "Visual Studio 17 2022" -A x64`
2. `cmake --build build --config <Config> --parallel`
3. проверяет, что получился `build\<Config>\Solstice.dll`, и (если задан
   `-McMods`) копирует туда.

## Вручную (если CLion/Rider)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
```

Результат: `build\Release\Solstice.dll` (+ `Solstice.pdb`).

## После сборки — что проверить в игре

1. `.diag` — версия/дата сборки (сразу видно, что запустился новый DLL, а не
   старый из кеша), сколько сигнатур нашлось, сколько перехватов встало.
   Если сигнатуры не нашлись — билд не под эту версию игры
   (см. `docs/UPDATE_1.21.70_RU.md`).
2. `OreMinerV2`: настройка **Bot** (в чат уходит команда из **Bot GameMode
   Cmd**, по умолчанию `gm`; дальность — **Bot Range**), **Human Break**
   (ломание за реальное время) и **Bot** в связке.
3. `RegionFill`: `Nearest First` (по умолчанию включено — идёт от ближайшего
   блока), рамка следующего блока видна в мире.
4. `Notifications`: карточки по умолчанию справа снизу, положение меняется
   настройкой **Position**.

## Частые ошибки

| Ошибка | Причина / что делать |
|---|---|
| `The ld command is not available` | не установлен MSYS2 binutils, либо `C:\msys64\mingw64\bin` не в PATH |
| `fxc.exe не найден` / shader errors | нет Windows SDK (ставится с VS 2022) |
| `fatal error C1083: Windows.h` | собирается не MSVC-тулчейном (MinGW/Clang без Windows SDK) |
| `C2084/C2872` после добавления нового .cpp | unity-сборка склеила файлы; новый файл нужно добавить в список `SKIP_UNITY_BUILD_INCLUSION` в `CMakeLists.txt` |
| Куча `LNK2038` про `_ITERATOR_DEBUG_LEVEL` | смешаны Debug/Release объекты — удалите `build` и соберите заново |
