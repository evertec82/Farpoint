param(
    [string]$GamePath,
    [ValidateSet('Aim','Gamepad')][string]$Controller = 'Aim',
    [ValidateSet(0,30,60)][int]$MirrorFps = 30,
    [ValidateSet(960,1440,1536,1728,1920,2112,2160,2400,2496,2688,3072,3456,3840)][int]$EyeWidth = 1536,
    [ValidateRange(60,120)][int]$FovPercent = 110,
    [ValidateSet(0,1)][int]$MatchHeadsetFov = 1,
    [switch]$NoGui,
    [switch]$ValidateOnly
)
$ErrorActionPreference = 'Stop'
$installRoot = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $PSScriptRoot 'shadps4.exe'
$settingsFile = Join-Path $PSScriptRoot 'farpoint-settings.json'
if (-not $GamePath) {
    $GamePath = Join-Path $installRoot 'games/CUSA04508/files/uroot/eboot.bin'
    if (Test-Path $settingsFile) {
        $saved = Get-Content $settingsFile -Raw | ConvertFrom-Json
        if ($saved.GamePath) { $GamePath = $saved.GamePath }
        if (-not $PSBoundParameters.ContainsKey('Controller') -and $saved.Controller -in @('Aim','Gamepad')) { $Controller = $saved.Controller }
        if (-not $PSBoundParameters.ContainsKey('MirrorFps') -and $saved.MirrorFps -in @(0,30,60)) { $MirrorFps = [int]$saved.MirrorFps }
        if (-not $PSBoundParameters.ContainsKey('EyeWidth') -and $saved.EyeWidth -in @(960,1440,1536,1728,1920,2112,2160,2400,2496,2688,3072,3456,3840)) { $EyeWidth = [int]$saved.EyeWidth }
        if (-not $PSBoundParameters.ContainsKey('FovPercent') -and $saved.FovPercent -ge 60 -and $saved.FovPercent -le 120) { $FovPercent = [int]$saved.FovPercent }
        if (-not $PSBoundParameters.ContainsKey('MatchHeadsetFov') -and $null -ne $saved.MatchHeadsetFov) { $MatchHeadsetFov = [int][bool]$saved.MatchHeadsetFov }
    }
}
if (-not $NoGui -and -not $ValidateOnly) {
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing
    [System.Windows.Forms.Application]::EnableVisualStyles()
    $form = New-Object System.Windows.Forms.Form
    $form.Text = 'Farpoint PC VR - v0.9.6 prerelease'
    $form.ClientSize = New-Object System.Drawing.Size(620,520)
    $form.StartPosition = 'CenterScreen'
    $form.FormBorderStyle = 'FixedDialog'
    $form.MaximizeBox = $false
    $label = New-Object System.Windows.Forms.Label
    $label.Text = 'Farpoint 1.00 (CUSA04508). Gameplay and weapon tracking need headset testing.'
    $label.SetBounds(18,16,585,38); $form.Controls.Add($label)
    $pathLabel = New-Object System.Windows.Forms.Label
    $pathLabel.Text = 'Extracted eboot.bin'; $pathLabel.SetBounds(18,60,560,20); $form.Controls.Add($pathLabel)
    $pathBox = New-Object System.Windows.Forms.TextBox
    $pathBox.Text = $GamePath; $pathBox.SetBounds(18,83,490,24); $form.Controls.Add($pathBox)
    $browse = New-Object System.Windows.Forms.Button
    $browse.Text = 'Browse...'; $browse.SetBounds(518,81,83,27); $form.Controls.Add($browse)
    $browse.Add_Click({
        $dialog = New-Object System.Windows.Forms.OpenFileDialog
        $dialog.Filter = 'Game executable (eboot.bin)|eboot.bin'
        if ($dialog.ShowDialog() -eq 'OK') { $pathBox.Text = $dialog.FileName }
        $dialog.Dispose()
    })
    $controlLabel = New-Object System.Windows.Forms.Label
    $controlLabel.Text = 'Controls'; $controlLabel.SetBounds(18,123,270,20); $form.Controls.Add($controlLabel)
    $controls = New-Object System.Windows.Forms.ComboBox
    $controls.DropDownStyle = 'DropDownList'; $controls.SetBounds(18,147,360,25)
    [void]$controls.Items.Add('VR controllers / tracked Aim weapon (experimental)')
    [void]$controls.Items.Add('Gamepad / DualShock mode')
    $controls.SelectedIndex = if ($Controller -eq 'Aim') { 0 } else { 1 }; $form.Controls.Add($controls)
    $mirrorLabel = New-Object System.Windows.Forms.Label
    $mirrorLabel.Text = 'Desktop mirror'; $mirrorLabel.SetBounds(395,123,205,20); $form.Controls.Add($mirrorLabel)
    $mirror = New-Object System.Windows.Forms.ComboBox
    $mirror.DropDownStyle = 'DropDownList'; $mirror.SetBounds(395,147,205,25)
    [void]$mirror.Items.Add('60 FPS'); [void]$mirror.Items.Add('30 FPS'); [void]$mirror.Items.Add('Uncapped')
    $mirror.SelectedIndex = if ($MirrorFps -eq 60) { 0 } elseif ($MirrorFps -eq 30) { 1 } else { 2 }; $form.Controls.Add($mirror)
    $resolutionLabel = New-Object System.Windows.Forms.Label
    $resolutionLabel.Text = 'Headset resolution per eye'; $resolutionLabel.SetBounds(18,187,560,20); $form.Controls.Add($resolutionLabel)
    $resolution = New-Object System.Windows.Forms.ComboBox
    $resolution.DropDownStyle = 'DropDownList'; $resolution.SetBounds(18,211,582,25)
    [void]$resolution.Items.Add('3840 x 4320 per eye (highest)')
    [void]$resolution.Items.Add('3456 x 3888 per eye')
    [void]$resolution.Items.Add('3072 x 3456 per eye - Virtual Desktop Godlike (3072 x 3264)')
    [void]$resolution.Items.Add('2688 x 3024 per eye - Virtual Desktop Ultra (2688 x 2880)')
    [void]$resolution.Items.Add('2496 x 2808 per eye - Virtual Desktop High (2496 x 2688)')
    [void]$resolution.Items.Add('2400 x 2700 per eye')
    [void]$resolution.Items.Add('2160 x 2430 per eye')
    [void]$resolution.Items.Add('2112 x 2376 per eye - Virtual Desktop Medium (2112 x 2304)')
    [void]$resolution.Items.Add('1920 x 2160 per eye')
    [void]$resolution.Items.Add('1728 x 1944 per eye - Virtual Desktop Low (1728 x 1824)')
    [void]$resolution.Items.Add('1536 x 1728 per eye')
    [void]$resolution.Items.Add('1440 x 1620 per eye')
    [void]$resolution.Items.Add('Original PSVR - 960 x 1080 per eye')
    $resolution.SelectedIndex = [array]::IndexOf(@(3840,3456,3072,2688,2496,2400,2160,2112,1920,1728,1536,1440,960), $EyeWidth)
    $form.Controls.Add($resolution)
    $fovLabel = New-Object System.Windows.Forms.Label
    $matchFov = New-Object System.Windows.Forms.CheckBox
    $matchFov.Text = 'Match the headset''s field of view (recommended). Off: use a PlayStation VR''s field of view.'
    $matchFov.Checked = [bool]$MatchHeadsetFov; $matchFov.SetBounds(18,247,582,22); $form.Controls.Add($matchFov)
    $fovText = { "Rendered FOV: $($fovSlider.Value)% of " + $(if ($matchFov.Checked) { 'what the headset shows' } else { 'a PlayStation VR''s view' }) }
    $fovLabel.SetBounds(18,279,580,20); $form.Controls.Add($fovLabel)
    $fovSlider = New-Object System.Windows.Forms.TrackBar
    $fovSlider.Minimum = 60; $fovSlider.Maximum = 120
    $fovSlider.TickFrequency = 10; $fovSlider.SmallChange = 1; $fovSlider.LargeChange = 10
    $fovSlider.Value = $FovPercent; $fovSlider.SetBounds(18,302,582,45)
    $fovLabel.Text = & $fovText
    $fovSlider.Add_ValueChanged({ $fovLabel.Text = & $fovText })
    $matchFov.Add_CheckedChanged({ $fovLabel.Text = & $fovText })
    $form.Controls.Add($fovSlider)
    $fovHelp = New-Object System.Windows.Forms.Label
    $fovHelp.Text = '60% (narrower)        100% (exact fit, edges show on head turns)        110% (recommended)        120%'
    $fovHelp.SetBounds(18,349,580,20); $form.Controls.Add($fovHelp)
    $info = New-Object System.Windows.Forms.Label
    $info.Text = 'Connect the headset through your active OpenXR runtime before starting. Higher resolution uses the game''s stereo scaling; the game keeps a PSVR''s picture shape, so heights are 3-7% taller than Virtual Desktop''s. Lower resolutions perform better. The mirror setting does not cap headset frames.'
    $info.SetBounds(18,385,580,60); $form.Controls.Add($info)
    $play = New-Object System.Windows.Forms.Button
    $play.Text = 'Start Farpoint'; $play.SetBounds(455,470,145,32)
    $play.DialogResult = 'OK'; $form.AcceptButton = $play; $form.Controls.Add($play)
    if ($form.ShowDialog() -ne 'OK') { $form.Dispose(); return }
    $GamePath = $pathBox.Text
    $Controller = if ($controls.SelectedIndex -eq 0) { 'Aim' } else { 'Gamepad' }
    $MirrorFps = @(60,30,0)[$mirror.SelectedIndex]
    $EyeWidth = @(3840,3456,3072,2688,2496,2400,2160,2112,1920,1728,1536,1440,960)[$resolution.SelectedIndex]
    $FovPercent = $fovSlider.Value
    $MatchHeadsetFov = [int]$matchFov.Checked
    $form.Dispose()
}
if (-not (Test-Path -LiteralPath $exe)) { throw "Missing emulator: $exe" }
& (Join-Path $PSScriptRoot 'initialize-farpoint.ps1') -GamePath $GamePath
$GamePath = (Resolve-Path -LiteralPath $GamePath).Path
if ([IO.Path]::GetFileName($GamePath) -ne 'eboot.bin') { throw 'Select the extracted Farpoint eboot.bin.' }
# Reject a different executable rather than applying the prototype ABI to another game/version.
$expectedHash = '92A21FF9E309CE5DD58B058C4B12329463697BB27FDA98B5DA353E0A73BD9C0F'
if ((Get-FileHash -LiteralPath $GamePath -Algorithm SHA256).Hash -ne $expectedHash) {
    throw 'This build currently supports only the tested Farpoint CUSA04508 version 1.00 executable.'
}
# Local profiles contain the user's extracted game configuration and are not distributed
# with the source. All retain the existing lighting workaround.
$resolutionProfile = Join-Path $PSScriptRoot ("resolution-profiles/eye-$EyeWidth.pak")
if (-not (Test-Path -LiteralPath $resolutionProfile)) { throw "Missing local resolution profile: $resolutionProfile" }
$overridePath = Join-Path (Split-Path $GamePath -Parent) 'refuge/content/paks/pakchunk99-PCVR_P.pak'
if ($ValidateOnly) {
    [pscustomobject]@{ GamePath=$GamePath; Controller=$Controller; MirrorFps=$MirrorFps; EyeWidth=$EyeWidth; FovPercent=$FovPercent; MatchHeadsetFov=$MatchHeadsetFov; Executable=$exe }
    return
}
if (Get-Process shadps4 -ErrorAction SilentlyContinue) { throw 'Close the running emulator before starting Farpoint.' }
Copy-Item -LiteralPath $resolutionProfile -Destination $overridePath -Force
$configPath = Join-Path $PSScriptRoot 'user/config.json'
if (-not (Test-Path $configPath)) { throw 'Missing emulator profile. Use the complete development installation.' }
$config = Get-Content $configPath -Raw | ConvertFrom-Json
$config.General | Add-Member -NotePropertyName redzone_patches -NotePropertyValue $true -Force
# Supersampled stereo targets exceed the original console direct-memory budget.
# Keep a larger existing allowance if the user has configured one.
$requiredExtraMemoryMb = if ($EyeWidth -ge 3456) { 8192 } elseif ($EyeWidth -ge 3072) { 6144 } elseif ($EyeWidth -ge 2160) { 4096 } elseif ($EyeWidth -ge 1440) { 2048 } else { 0 }
$config.General.extra_dmem_in_mbytes = [Math]::Max([int]$config.General.extra_dmem_in_mbytes, $requiredExtraMemoryMb)
$config.Input.use_special_pad = $Controller -eq 'Aim'
$config.Input.special_pad_class = 9
if (-not $config.PSObject.Properties['Network'] -or $null -eq $config.Network) {
    $config | Add-Member -NotePropertyName Network -NotePropertyValue ([pscustomobject]@{}) -Force
}
$config.Network | Add-Member -NotePropertyName connected_to_network -NotePropertyValue $false -Force
$config.Network | Add-Member -NotePropertyName shad_net_enabled -NotePropertyValue $false -Force
# Preserve compatibility with profiles that have not yet been migrated by the emulator.
foreach ($name in @('connected_to_network', 'shad_net_enabled')) {
    if ($config.General.PSObject.Properties[$name]) { $config.General.$name = $false }
}
$config | ConvertTo-Json -Depth 30 | Set-Content -LiteralPath $configPath -Encoding UTF8
@{ GamePath=$GamePath; Controller=$Controller; MirrorFps=$MirrorFps; EyeWidth=$EyeWidth; FovPercent=$FovPercent; MatchHeadsetFov=$MatchHeadsetFov } | ConvertTo-Json | Set-Content -LiteralPath $settingsFile -Encoding UTF8
$env:SHADPS4_OPENXR = '1'; $env:SHADPS4_VR = '1'
# The percentage is of what the headset itself shows (as the OpenXR runtime reports it) or, with
# the option off, of a PlayStation VR's field of view. Above 100 leaves a margin that hides the
# picture's edges when the runtime re-aims a frame during head movement.
$env:SHADPS4_VR_FOV = [string]$FovPercent
$env:SHADPS4_VR_FOV_OF = if ($MatchHeadsetFov) { 'headset' } else { '' }
$env:SHADPS4_XR_WAIT = '0'; $env:SHADPS4_XR_PAUSE = '0'
$env:SHADPS4_XR_GAMEPAD_LAYOUT = '1'
$env:SHADPS4_XR_SWAP_CIRCLE_R3 = '1'
$env:SHADPS4_XR_SWAP_GRIPS = '1'
$env:SHADPS4_XR_PAD_HAND = 'right'
$env:SHADPS4_XR_TOGGLE_L3 = '1'
$env:SHADPS4_GPU_WAIT_TIMING = '1'
if (-not $env:SHADPS4_SUBMIT_BATCH_SIZE) { $env:SHADPS4_SUBMIT_BATCH_SIZE = '32' }
$env:SHADPS4_ALLOCATION_TRACE = '1'
$env:SHADPS4_TEXTURE_SOURCE_CAPTURE = $null
$env:SHADPS4_XR_PAD_PITCH = '-20'
$env:SHADPS4_XR_PAD_OFFSET = '0,0,-0.1778'
$env:SHADPS4_VR_WINDOW_FPS = [string]$MirrorFps
$env:SHADPS4_FARPOINT_OFFLINE_SCORE = '1'
$env:SHADPS4_FARPOINT_EYE_WIDTH = ''
# Astro-specific patches and automation must not leak into this title.
$env:SHADPS4_TITLE_RESOLUTION = 'title'; $env:SHADPS4_TITLE_EYE_WIDTH = ''
$env:SHADPS4_VR_PACE = '1'; $env:SHADPS4_VR_FPS_CAP = ''
$env:SHADPS4_INPUT_SCRIPT = ''; $env:SHADPS4_LIVE_INPUT = ''
$env:SHADPS4_XR_TEST_PRESS = ''; $env:SHADPS4_XR_TEST_TURN = ''
$logRoot = Join-Path $PSScriptRoot 'user/log'
New-Item -ItemType Directory -Path $logRoot -Force | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$priorLog = Join-Path $logRoot 'shad_log.txt'
if (Test-Path -LiteralPath $priorLog) {
    Copy-Item -LiteralPath $priorLog -Destination (Join-Path $logRoot "previous-$stamp.txt")
}
@{ Started=(Get-Date).ToString('o'); Executable=$exe; SHA256=(Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash; GameSHA256=$expectedHash; EyeWidth=$EyeWidth; FovPercent=$FovPercent; MatchHeadsetFov=$MatchHeadsetFov; MirrorFps=$MirrorFps; Controller=$Controller } | ConvertTo-Json | Set-Content (Join-Path $logRoot "session-$stamp.json") -Encoding UTF8
$stdoutPath = Join-Path $logRoot "console-$stamp.stdout.txt"
$stderrPath = Join-Path $logRoot "console-$stamp.stderr.txt"
$process = Start-Process -FilePath $exe -WorkingDirectory $PSScriptRoot -ArgumentList @('-g',('"' + $GamePath + '"')) -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath -PassThru
$processHandle = $process.Handle
Write-Host "Farpoint started. Log: $PSScriptRoot\user\log\shad_log.txt"
$process.WaitForExit()
$exitCode = $process.ExitCode
$exitHex = if ($null -ne $exitCode) { '0x{0:X8}' -f [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$exitCode), 0) } else { 'unavailable' }
@{ Ended=(Get-Date).ToString('o'); ProcessId=$process.Id; ExitCode=$exitCode; ExitCodeHex=$exitHex; StandardOutput=$stdoutPath; StandardError=$stderrPath } | ConvertTo-Json | Set-Content (Join-Path $logRoot "exit-$stamp.json") -Encoding UTF8
if ($exitCode -ne 0) { throw "Farpoint ended with code $exitCode ($exitHex). See user\log and collect-crash-report.ps1." }

