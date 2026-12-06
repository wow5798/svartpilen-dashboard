$ErrorActionPreference = "Stop"

$FontPath = Join-Path $PSScriptRoot "..\fonts\DINish-Bold.ttf"
if (-not (Test-Path $FontPath)) {
    throw "DINish-Bold.ttf not found: $FontPath"
}

$Sizes = @(28, 88, 96)
foreach ($Size in $Sizes) {
    $FontName = "lv_font_dinish_bold_$Size"
    $Output = Join-Path $PSScriptRoot "font_dinish_bold_$Size.c"

    npx --yes lv_font_conv `
        --font $FontPath `
        --size $Size `
        --bpp 4 `
        --range 0x20-0x7e,0xb0 `
        --format lvgl `
        --lv-font-name $FontName `
        --no-compress `
        -o $Output

    if ($LASTEXITCODE -ne 0) {
        throw "Font conversion failed: $FontName (exit=$LASTEXITCODE)"
    }

    $Source = [IO.File]::ReadAllText($Output)
    $Source = $Source.Replace('#include "lvgl/lvgl.h"', '#include "lvgl.h"')
    [IO.File]::WriteAllText($Output, $Source, [Text.UTF8Encoding]::new($false))
}

# 112 px for the SPEED / GEAR values: digits, "-", "N" and space only.
$FontName = "lv_font_dinish_bold_112"
$Output = Join-Path $PSScriptRoot "font_dinish_bold_112.c"
npx --yes lv_font_conv `
    --font $FontPath `
    --size 112 `
    --bpp 4 `
    --range 0x20,0x2D,0x30-0x39,0x4E `
    --format lvgl `
    --lv-font-name $FontName `
    --no-compress `
    -o $Output
if ($LASTEXITCODE -ne 0) {
    throw "Font conversion failed: $FontName (exit=$LASTEXITCODE)"
}
$Source = [IO.File]::ReadAllText($Output)
$Source = $Source.Replace('#include "lvgl/lvgl.h"', '#include "lvgl.h"')
[IO.File]::WriteAllText($Output, $Source, [Text.UTF8Encoding]::new($false))

Write-Host "DINish Bold LVGL fonts generated successfully."
