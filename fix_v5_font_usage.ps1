$ErrorActionPreference = "Stop"

$MainFile = Join-Path (Get-Location) "main\main.c"

if (-not (Test-Path $MainFile)) {
    throw "main\main.c not found. Run this script from C:\Projects\svartpilen-dashboard."
}

$source = [System.IO.File]::ReadAllText($MainFile)
$original = $source

# Replace only the font argument belonging to each numeric value label.
$replacements = @(
    @{
        Name = "SPEED"
        Pattern = '(?s)(speed_value\s*=\s*make_label\(speed_panel,\s*"118",.*?&)\s*lv_font_montserrat_48'
        Replacement = '${1}lv_font_lato_64'
    },
    @{
        Name = "GEAR"
        Pattern = '(?s)(gear_value\s*=\s*make_label\(gear_panel,\s*"4",.*?&)\s*lv_font_montserrat_48'
        Replacement = '${1}lv_font_lato_72'
    },
    @{
        Name = "COOLANT"
        Pattern = '(?s)(coolant_value\s*=\s*make_label\(right_panel,\s*"86",.*?&)\s*lv_font_montserrat_32'
        Replacement = '${1}lv_font_lato_40'
    },
    @{
        Name = "VOLTAGE"
        Pattern = '(?s)(voltage_value\s*=\s*make_label\(right_panel,\s*"13\.8",.*?&)\s*lv_font_montserrat_32'
        Replacement = '${1}lv_font_lato_40'
    },
    @{
        Name = "TRIP"
        Pattern = '(?s)(trip_value\s*=\s*make_label\(trip_panel,\s*"142\.7",.*?&)\s*lv_font_montserrat_32'
        Replacement = '${1}lv_font_lato_40'
    }
)

foreach ($item in $replacements) {
    $updated = [regex]::Replace($source, $item.Pattern, $item.Replacement, 1)
    if ($updated -eq $source) {
        throw "Could not locate the expected $($item.Name) font assignment. No file was changed."
    }
    $source = $updated
}

# Increase label heights to fit the actual font line heights.
$source = $source.Replace('"118", 12, 34, 270, 116,', '"118", 8, 30, 270, 124,')
$source = $source.Replace('"4", 12, 34, 164, 118,', '"4", 12, 28, 164, 128,')
$source = $source.Replace('"86", 112, 7, 104, 52,', '"86", 112, 4, 104, 62,')
$source = $source.Replace('"13.8", 104, 84, 116, 52,', '"13.8", 104, 78, 116, 64,')
$source = $source.Replace('"142.7", 132, 8, 178, 62,', '"142.7", 132, 2, 178, 72,')

$required = @(
    'speed_value\s*=.*?lv_font_lato_64',
    'gear_value\s*=.*?lv_font_lato_72',
    'coolant_value\s*=.*?lv_font_lato_40',
    'voltage_value\s*=.*?lv_font_lato_40',
    'trip_value\s*=.*?lv_font_lato_40'
)

foreach ($pattern in $required) {
    if (-not [regex]::IsMatch($source, $pattern, [System.Text.RegularExpressions.RegexOptions]::Singleline)) {
        throw "Post-check failed: $pattern"
    }
}

if ($source -eq $original) {
    throw "No changes were made."
}

$backup = "$MainFile.bak_before_font_fix"
Copy-Item $MainFile $backup -Force
[System.IO.File]::WriteAllText($MainFile, $source, [System.Text.UTF8Encoding]::new($false))

Write-Host "Updated main.c. Backup: $backup"
Write-Host "Applied font assignments:"
Select-String -Path $MainFile -Pattern 'speed_value\s*=|gear_value\s*=|coolant_value\s*=|voltage_value\s*=|trip_value\s*=' -Context 0,1
