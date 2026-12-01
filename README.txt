# Svartpilen Dashboard Font/Layout Update v2

## Changes
- SPEED: DINish Bold 80px -> 88px
- GEAR: DINish Bold 88px -> 96px
- COOLANT numeric value: x=112 -> 102 (10px left)
- VOLTAGE numeric value: x=104 -> 94 (10px left)
- TRIP numeric value: x=132,y=8 -> x=122,y=14 (10px left, 6px down)
- All other text remains DINish SemiBold.

## Apply
Extract this ZIP into `C:\Projects\svartpilen-dashboard`, overwriting:
- `main\main.c`
- `main\CMakeLists.txt`
- `main\generate_dinish_semibold.ps1`
- `main\generate_dinish_bold.ps1`
- `fonts\DINish-SemiBold.ttf`
- `fonts\DINish-Bold.ttf`

Then run from the project root in PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File .\main\generate_dinish_semibold.ps1
powershell -ExecutionPolicy Bypass -File .\main\generate_dinish_bold.ps1
idf.py fullclean
idf.py build
idf.py -p COM4 flash
```

The font scripts normalize the generated LVGL include to `#include "lvgl.h"` for this project.


Layout v3 adjustments:
- SPEED value moved down 10 px (local Y 32 -> 42).
- GEAR value moved down 20 px (local Y 26 -> 46).
- TRIP value moved down 5 px (local Y 14 -> 19).
- Header 701 moved left 20 px (X 210 -> 190).
