param(
    [string]$GamePath,
    [ValidateSet('Aim','Gamepad')][string]$Controller = 'Aim',
    [ValidateSet(0,30,60)][int]$MirrorFps = 30,
    [ValidateSet(960,1440,1536,1728,1920,2112,2160,2400,2496,2688,3072,3456,3840)][int]$EyeWidth = 1536,
    [ValidateRange(60,120)][int]$FovPercent = 110,
    [ValidateSet(0,1)][int]$MatchHeadsetFov = 1,
    [ValidateSet(0,1)][int]$MoveByHead = 0,
    [ValidateSet(0,1)][int]$GodMode = 0,
    [ValidateSet(0,1)][int]$NoOverheat = 0,
    [ValidateRange(1,100)][int]$DamageMultiplier = 1,
    [ValidateSet(0,1)][int]$Crouch = 0,
    [ValidateSet(0,1)][int]$WideCulling = 0,
    [ValidateSet(0,1)][int]$SteadyShadows = 0,
    [ValidateSet(0,1)][int]$SharpEdges = 0,
    [ValidateSet(0,1)][int]$SkipHidden = 0,
    [ValidateRange(50,100)][int]$InnerViewPercent = 100,
    [ValidateSet('fxaa','dlaa','quality','balanced','performance','ultra_performance')][string]$AntiAliasing,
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
        if (-not $PSBoundParameters.ContainsKey('MoveByHead') -and $null -ne $saved.MoveByHead) { $MoveByHead = [int][bool]$saved.MoveByHead }
        elseif (-not $PSBoundParameters.ContainsKey('MoveByHead') -and $env:SHADPS4_XR_MOVE_BY -eq 'head') { $MoveByHead = 1 }
        if (-not $PSBoundParameters.ContainsKey('GodMode')) { if ($null -ne $saved.GodMode) { $GodMode = [int][bool]$saved.GodMode } elseif ($env:SHADPS4_FARPOINT_GOD -eq '1') { $GodMode = 1 } }
        if (-not $PSBoundParameters.ContainsKey('NoOverheat')) { if ($null -ne $saved.NoOverheat) { $NoOverheat = [int][bool]$saved.NoOverheat } elseif ($env:SHADPS4_FARPOINT_NO_OVERHEAT -eq '1') { $NoOverheat = 1 } }
        if (-not $PSBoundParameters.ContainsKey('Crouch') -and $null -ne $saved.Crouch) { $Crouch = [int][bool]$saved.Crouch }
        if (-not $PSBoundParameters.ContainsKey('WideCulling') -and $null -ne $saved.WideCulling) { $WideCulling = [int][bool]$saved.WideCulling }
        if (-not $PSBoundParameters.ContainsKey('SteadyShadows') -and $null -ne $saved.SteadyShadows) { $SteadyShadows = [int][bool]$saved.SteadyShadows }
        if (-not $PSBoundParameters.ContainsKey('SharpEdges') -and $null -ne $saved.SharpEdges) { $SharpEdges = [int][bool]$saved.SharpEdges }
        if (-not $PSBoundParameters.ContainsKey('SkipHidden') -and $null -ne $saved.SkipHidden) { $SkipHidden = [int][bool]$saved.SkipHidden }
        if (-not $PSBoundParameters.ContainsKey('InnerViewPercent') -and $saved.InnerViewPercent -ge 50 -and $saved.InnerViewPercent -le 100) { $InnerViewPercent = [int]$saved.InnerViewPercent }
        if (-not $PSBoundParameters.ContainsKey('DamageMultiplier')) {
            $savedDamage = if ($null -ne $saved.DamageMultiplier) { $saved.DamageMultiplier } else { $env:SHADPS4_FARPOINT_DAMAGE }
            $parsedDamage = 0
            if ([int]::TryParse([string]$savedDamage, [ref]$parsedDamage) -and $parsedDamage -ge 1 -and $parsedDamage -le 100) { $DamageMultiplier = $parsedDamage }
        }
    }
}
# Anti-aliasing and the DLSS mode live in the emulator's own VR settings (user/vr_settings.json,
# also changed by the in-game menu, Insert); the choice here is written there before the start.
# The game's render size for a DLSS mode is chosen once, at start.
$vrSettingsFile = Join-Path $PSScriptRoot 'user/vr_settings.json'
$antiAliasingChoices = @('fxaa','dlaa','quality','balanced','performance','ultra_performance')
$vrSettings = $null
if (Test-Path -LiteralPath $vrSettingsFile) {
    try { $vrSettings = Get-Content -LiteralPath $vrSettingsFile -Raw | ConvertFrom-Json } catch { $vrSettings = $null }
}
if (-not $AntiAliasing) {
    $AntiAliasing = 'fxaa'
    if ($vrSettings -and $vrSettings.anti_aliasing -eq 'dlaa') {
        $AntiAliasing = if ($vrSettings.dlss_mode -in $antiAliasingChoices[2..5]) { [string]$vrSettings.dlss_mode } else { 'dlaa' }
    }
}
if (-not $NoGui -and -not $ValidateOnly) {
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing
    [System.Windows.Forms.Application]::EnableVisualStyles()
    $form = New-Object System.Windows.Forms.Form
    $form.Text = 'Farpoint PC VR - v0.9.6 prerelease'
    $form.ClientSize = New-Object System.Drawing.Size(620,730)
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
    $aaLabel = New-Object System.Windows.Forms.Label
    $aaLabel.Text = 'Anti-aliasing (DLAA and DLSS: NVIDIA RTX only; DLSS draws each eye smaller, then rebuilds it)'
    $aaLabel.SetBounds(18,247,582,20); $form.Controls.Add($aaLabel)
    $antiAliasingBox = New-Object System.Windows.Forms.ComboBox
    $antiAliasingBox.DropDownStyle = 'DropDownList'; $antiAliasingBox.SetBounds(18,271,582,25)
    [void]$antiAliasingBox.Items.Add('The game''s FXAA')
    [void]$antiAliasingBox.Items.Add('NVIDIA DLAA - full resolution')
    [void]$antiAliasingBox.Items.Add('NVIDIA DLSS Quality - draws each eye at 67%')
    [void]$antiAliasingBox.Items.Add('NVIDIA DLSS Balanced - draws each eye at 58%')
    [void]$antiAliasingBox.Items.Add('NVIDIA DLSS Performance - draws each eye at 50%')
    [void]$antiAliasingBox.Items.Add('NVIDIA DLSS Ultra Performance - draws each eye at 33%')
    $antiAliasingBox.SelectedIndex = [array]::IndexOf($antiAliasingChoices, $AntiAliasing)
    $form.Controls.Add($antiAliasingBox)
    $fovLabel = New-Object System.Windows.Forms.Label
    $matchFov = New-Object System.Windows.Forms.CheckBox
    $matchFov.Text = 'Match the headset''s field of view (recommended). Off: use a PlayStation VR''s field of view.'
    $matchFov.Checked = [bool]$MatchHeadsetFov; $matchFov.SetBounds(18,307,582,22); $form.Controls.Add($matchFov)
    $fovText = { "Rendered FOV: $($fovSlider.Value)% of " + $(if ($matchFov.Checked) { 'what the headset shows' } else { 'a PlayStation VR''s view' }) }
    $fovLabel.SetBounds(18,339,580,20); $form.Controls.Add($fovLabel)
    $fovSlider = New-Object System.Windows.Forms.TrackBar
    $fovSlider.Minimum = 60; $fovSlider.Maximum = 120
    $fovSlider.TickFrequency = 10; $fovSlider.SmallChange = 1; $fovSlider.LargeChange = 10
    $fovSlider.Value = $FovPercent; $fovSlider.SetBounds(18,362,582,45)
    $fovLabel.Text = & $fovText
    $fovSlider.Add_ValueChanged({ $fovLabel.Text = & $fovText })
    $matchFov.Add_CheckedChanged({ $fovLabel.Text = & $fovText })
    $form.Controls.Add($fovSlider)
    $fovHelp = New-Object System.Windows.Forms.Label
    $fovHelp.Text = '60% (narrower)        100% (exact fit, edges show on head turns)        110% (recommended)        120%'
    $fovHelp.SetBounds(18,409,580,20); $form.Controls.Add($fovHelp)
    $moveHeadBox = New-Object System.Windows.Forms.CheckBox
    $moveHeadBox.Text = 'Walk the way I look (head-oriented movement). Off: walk the way the gun points.'
    $moveHeadBox.Checked = [bool]$MoveByHead; $moveHeadBox.SetBounds(18,439,582,22); $form.Controls.Add($moveHeadBox)
    $crouchBox = New-Object System.Windows.Forms.CheckBox
    $crouchBox.Text = 'Crouch: right stick down, and again to stand'
    $crouchBox.Checked = [bool]$Crouch; $crouchBox.SetBounds(18,469,285,22); $form.Controls.Add($crouchBox)
    $wideCullBox = New-Object System.Windows.Forms.CheckBox
    $wideCullBox.Text = 'Draw objects at the right eye''s outer edge'
    $wideCullBox.Checked = [bool]$WideCulling; $wideCullBox.SetBounds(305,469,300,22); $form.Controls.Add($wideCullBox)
    $steadyShadowBox = New-Object System.Windows.Forms.CheckBox
    $steadyShadowBox.Text = 'Fit the sun''s shadows around me, not around where I look (steadier, slightly softer)'
    $steadyShadowBox.Checked = [bool]$SteadyShadows; $steadyShadowBox.SetBounds(18,499,582,22); $steadyShadowBox.Visible = $false; $form.Controls.Add($steadyShadowBox)
    $sharpEdgeBox = New-Object System.Windows.Forms.CheckBox
    $sharpEdgeBox.Text = 'No texture blur toward the edge of view (the game''s own; it shows as a moving soft layer)'
    $sharpEdgeBox.Checked = [bool]$SharpEdges; $sharpEdgeBox.SetBounds(18,499,582,22); $form.Controls.Add($sharpEdgeBox)
    $skipHiddenBox = New-Object System.Windows.Forms.CheckBox
    $skipHiddenBox.Text = 'Skip objects hidden behind others (much faster in closed-in levels)'
    $skipHiddenBox.Checked = [bool]$SkipHidden; $skipHiddenBox.SetBounds(18,529,582,22); $form.Controls.Add($skipHiddenBox)
    $godBox = New-Object System.Windows.Forms.CheckBox
    $godBox.Text = 'Cheat: take no damage'
    $godBox.Checked = [bool]$GodMode; $godBox.SetBounds(18,559,170,22); $form.Controls.Add($godBox)
    $overheatBox = New-Object System.Windows.Forms.CheckBox
    $overheatBox.Text = 'Cheat: weapons never overheat'
    $overheatBox.Checked = [bool]$NoOverheat; $overheatBox.SetBounds(195,559,210,22); $form.Controls.Add($overheatBox)
    $damageLabel = New-Object System.Windows.Forms.Label
    $damageLabel.Text = 'Cheat: enemy damage x'; $damageLabel.SetBounds(410,562,135,20); $form.Controls.Add($damageLabel)
    $damageBox = New-Object System.Windows.Forms.NumericUpDown
    $damageBox.Minimum = 1; $damageBox.Maximum = 100; $damageBox.Value = $DamageMultiplier
    $damageBox.SetBounds(548,559,52,22); $form.Controls.Add($damageBox)
    $info = New-Object System.Windows.Forms.Label
    $info.Text = 'Connect the headset through your active OpenXR runtime before starting. Higher resolution uses the game''s stereo scaling; the game keeps a PSVR''s picture shape, so heights are 3-7% taller than Virtual Desktop''s. Lower resolutions perform better. The mirror setting does not cap headset frames.'
    $info.SetBounds(18,595,580,60); $form.Controls.Add($info)
    $play = New-Object System.Windows.Forms.Button
    $play.Text = 'Start Farpoint'; $play.SetBounds(455,680,145,32)
    $play.DialogResult = 'OK'; $form.AcceptButton = $play; $form.Controls.Add($play)
    if ($form.ShowDialog() -ne 'OK') { $form.Dispose(); return }
    $GamePath = $pathBox.Text
    $Controller = if ($controls.SelectedIndex -eq 0) { 'Aim' } else { 'Gamepad' }
    $MirrorFps = @(60,30,0)[$mirror.SelectedIndex]
    $EyeWidth = @(3840,3456,3072,2688,2496,2400,2160,2112,1920,1728,1536,1440,960)[$resolution.SelectedIndex]
    $FovPercent = $fovSlider.Value
    $MatchHeadsetFov = [int]$matchFov.Checked
    $MoveByHead = [int]$moveHeadBox.Checked
    $GodMode = [int]$godBox.Checked
    $NoOverheat = [int]$overheatBox.Checked
    $DamageMultiplier = [int]$damageBox.Value
    $Crouch = [int]$crouchBox.Checked
    $WideCulling = [int]$wideCullBox.Checked
    $SteadyShadows = [int]$steadyShadowBox.Checked
    $SharpEdges = [int]$sharpEdgeBox.Checked
    $SkipHidden = [int]$skipHiddenBox.Checked
    $AntiAliasing = $antiAliasingChoices[$antiAliasingBox.SelectedIndex]
    $form.Dispose()
}
if (-not (Test-Path -LiteralPath $exe)) { throw "Missing emulator: $exe" }
& (Join-Path $PSScriptRoot 'initialize-farpoint.ps1') -GamePath $GamePath
$GamePath = (Resolve-Path -LiteralPath $GamePath).Path
if ([IO.Path]::GetFileName($GamePath) -ne 'eboot.bin') { throw 'Select the extracted Farpoint eboot.bin.' }
# Reject a different executable rather than applying the prototype ABI to another game/version.
$ebootHash = (Get-FileHash -LiteralPath $GamePath -Algorithm SHA256).Hash
$gameVersion = switch ($ebootHash) {
    '92A21FF9E309CE5DD58B058C4B12329463697BB27FDA98B5DA353E0A73BD9C0F' { '1.00'; break }
    'BA12A7B89CCFCBB5722794CAC1C5DF33B0C2B4FE6DD3C74286CB09DBB614BCB5' { '1.08'; break }
    default { throw 'This build currently supports Farpoint CUSA04508 version 1.00 or 1.08 executables.' }
}
# Local profiles contain the user's extracted game configuration and are not distributed
# with the source. All retain the existing lighting workaround.
$profileDir = if ($gameVersion -eq '1.08') { Join-Path $PSScriptRoot 'resolution-profiles/v1.08' } else { Join-Path $PSScriptRoot 'resolution-profiles' }
$resolutionProfile = Join-Path $profileDir ("eye-$EyeWidth.pak")
if (-not (Test-Path -LiteralPath $resolutionProfile)) { throw "Missing local resolution profile: $resolutionProfile" }
$overridePath = Join-Path (Split-Path $GamePath -Parent) 'refuge/content/paks/pakchunk99-PCVR_P.pak'
if ($ValidateOnly) {
    [pscustomobject]@{ GamePath=$GamePath; Controller=$Controller; MirrorFps=$MirrorFps; EyeWidth=$EyeWidth; FovPercent=$FovPercent; MatchHeadsetFov=$MatchHeadsetFov; MoveByHead=$MoveByHead; GodMode=$GodMode; NoOverheat=$NoOverheat; DamageMultiplier=$DamageMultiplier; Crouch=$Crouch; WideCulling=$WideCulling; SteadyShadows=$SteadyShadows; SharpEdges=$SharpEdges; SkipHidden=$SkipHidden; InnerViewPercent=$InnerViewPercent; AntiAliasing=$AntiAliasing; Executable=$exe }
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
@{ GamePath=$GamePath; Controller=$Controller; MirrorFps=$MirrorFps; EyeWidth=$EyeWidth; FovPercent=$FovPercent; MatchHeadsetFov=$MatchHeadsetFov; MoveByHead=$MoveByHead; GodMode=$GodMode; NoOverheat=$NoOverheat; DamageMultiplier=$DamageMultiplier; Crouch=$Crouch; WideCulling=$WideCulling; SteadyShadows=$SteadyShadows; SharpEdges=$SharpEdges; SkipHidden=$SkipHidden; InnerViewPercent=$InnerViewPercent } | ConvertTo-Json | Set-Content -LiteralPath $settingsFile -Encoding UTF8
# The anti-aliasing choice into the emulator's VR settings (other entries kept; no byte-order mark).
$vrOut = [ordered]@{}
if ($vrSettings) { foreach ($property in $vrSettings.PSObject.Properties) { $vrOut[$property.Name] = $property.Value } }
$vrOut['anti_aliasing'] = if ($AntiAliasing -eq 'fxaa') { 'fxaa' } else { 'dlaa' }
if ($AntiAliasing -ne 'fxaa') { $vrOut['dlss_mode'] = $AntiAliasing }
New-Item -ItemType Directory -Path (Split-Path $vrSettingsFile -Parent) -Force | Out-Null
[IO.File]::WriteAllText($vrSettingsFile, ($vrOut | ConvertTo-Json -Compress), (New-Object System.Text.UTF8Encoding $false))
# The launcher's choice is in vr_settings.json; a variable left from testing would override it.
$env:SHADPS4_FARPOINT_DLAA = ''
$env:SHADPS4_OPENXR = '1'; $env:SHADPS4_VR = '1'
# The percentage is of what the headset itself shows (as the OpenXR runtime reports it) or, with
# the option off, of a PlayStation VR's field of view. Above 100 leaves a margin that hides the
# picture's edges when the runtime re-aims a frame during head movement.
$env:SHADPS4_VR_FOV = [string]$FovPercent
$env:SHADPS4_VR_FOV_OF = if ($MatchHeadsetFov) { 'headset' } else { '' }
# Farpoint walks the way the gun points; 'head' has the emulator turn the stick so that it walks
# the way the player looks.
$env:SHADPS4_XR_MOVE_BY = if ($MoveByHead) { 'head' } else { '' }
# Play aids (off by default): no damage to the player, weapons that do not heat up, and damage
# to enemies multiplied.
$env:SHADPS4_FARPOINT_GOD = if ($GodMode) { '1' } else { '' }
$env:SHADPS4_FARPOINT_NO_OVERHEAT = if ($NoOverheat) { '1' } else { '' }
$env:SHADPS4_FARPOINT_DAMAGE = if ($DamageMultiplier -gt 1) { [string]$DamageMultiplier } else { '' }
# The right stick pulled down lowers the player by this many metres, and raises them again.
$env:SHADPS4_XR_CROUCH = if ($Crouch) { '0.45' } else { '' }
# Farpoint works out which objects are in view for the left eye and uses the answer for the right
# eye too, so a headset that shows more toward the temple than toward the nose loses distant
# objects at the right eye's outer edge. This widens the left eye's test to cover both. Two
# earlier ways are kept off: a wider picture (SHADPS4_VR_FOV_SYMMETRIC / _INNER) and a test of
# the right eye's own (SHADPS4_FARPOINT_RIGHT_EYE_CULLING) both made the sun's shadows change
# with head movement.
$env:SHADPS4_VR_FOV_SYMMETRIC = ''; $env:SHADPS4_VR_FOV_INNER = ''; $env:SHADPS4_FARPOINT_RIGHT_EYE_CULLING = ''
$env:SHADPS4_FARPOINT_WIDE_CULL = ''; $env:SHADPS4_FARPOINT_EITHER_EYE_CULL = if ($WideCulling) { '1' } else { '' }
# The game fits each of the sun's shadow maps to what the left eye faces, so shadows near the
# edges change as the head turns. This fits them around the player instead.
$env:SHADPS4_FARPOINT_SHADOWS_AROUND_PLAYER = ''
# Optional engine settings to try, one name=value per line in farpoint-cvars.txt beside this
# script (lines starting with # are ignored). A value with a '.' is a float, otherwise an integer.
$cvarFile = Join-Path $PSScriptRoot 'farpoint-cvars.txt'
# Farpoint blurs textures toward the edge of each eye's view (r.AdaptativeMipBias, 1 as shipped).
# In a headset it shows as a soft layer that moves over the scene; the checkbox holds it at 0.
# It is put first, so in game Ctrl+Shift+1 switches it when the box is ticked.
$cvarList = @()
if ($SharpEdges) { $cvarList += 'r.AdaptativeMipBias=0' }
# The emulator answers 'visible' to every hidden-object question the game asks the graphics card,
# so nothing behind a cliff is ever skipped. r.HZBOcclusion=1 has the game work it out another
# way (in a shader, read back), which does work here: about a third of the draws in closed-in
# levels. It comes second, so in game Ctrl+Shift+2 switches it when both boxes are ticked.
if ($SkipHidden) { $cvarList += 'r.HZBOcclusion=1' }
if (Test-Path -LiteralPath $cvarFile) { $cvarList += @(Get-Content -LiteralPath $cvarFile | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') }) }
$env:SHADPS4_FARPOINT_CVARS = ($cvarList -join ';')
$env:SHADPS4_XR_WAIT = '0'; $env:SHADPS4_XR_PAUSE = '0'
$env:SHADPS4_XR_GAMEPAD_LAYOUT = '1'
# The game's own full-stick turn rate (degrees a second; its setting, 30-60, saved as 49), used by the
# emulator's turn speed menu (Insert) above 100%. Set the variable yourself to override.
if (-not $env:SHADPS4_XR_GAME_TURN_RATE) { $env:SHADPS4_XR_GAME_TURN_RATE = '49' }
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
@{ Started=(Get-Date).ToString('o'); Executable=$exe; SHA256=(Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash; GameSHA256=$expectedHash; EyeWidth=$EyeWidth; FovPercent=$FovPercent; MatchHeadsetFov=$MatchHeadsetFov; MoveByHead=$MoveByHead; GodMode=$GodMode; NoOverheat=$NoOverheat; DamageMultiplier=$DamageMultiplier; Crouch=$Crouch; WideCulling=$WideCulling; SteadyShadows=$SteadyShadows; SharpEdges=$SharpEdges; SkipHidden=$SkipHidden; InnerViewPercent=$InnerViewPercent; AntiAliasing=$AntiAliasing; MirrorFps=$MirrorFps; Controller=$Controller } | ConvertTo-Json | Set-Content (Join-Path $logRoot "session-$stamp.json") -Encoding UTF8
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

