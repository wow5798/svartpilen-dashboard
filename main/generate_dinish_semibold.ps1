$ErrorActionPreference = "Stop"

$FontPath = Join-Path $PSScriptRoot "..\fonts\DINish-SemiBold.ttf"
if (-not (Test-Path $FontPath)) {
    throw "DINish-SemiBold.ttf not found: $FontPath"
}

$Sizes = @(14, 16, 20, 28, 40)
foreach ($Size in $Sizes) {
    $FontName = "lv_font_dinish_semibold_$Size"
    $Output = Join-Path $PSScriptRoot "font_dinish_semibold_$Size.c"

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

Write-Host "DINish SemiBold LVGL fonts generated successfully."
