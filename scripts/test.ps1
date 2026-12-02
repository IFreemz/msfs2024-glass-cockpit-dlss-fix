# Runs the offline test (build with scripts\build.ps1 -Test first). Needs an NVIDIA GPU with SM 6.6.
# Runs every case in build\test (dxgi.dll) and, if it was built, build\test-addon (the ReShade add-on under ReShade).
# Each writes overlay-*.png and glass-cockpit-dlss-fix.log in its folder.
$ErrorActionPreference = 'Stop'
$build = Join-Path (Split-Path $PSScriptRoot) 'build'
$cases = @(
    @{ Args = @(); Name = 'Offline test' }
    @{ Args = @('--fsr'); Name = 'Offline FSR test' }
    @{ Args = @('--vr'); Name = 'Offline VR test' }
    @{ Args = @('--screen-t0'); Name = 'Offline screen-in-t0 variant test' }
    # Another device is created and released before the sim's own (OptiScaler does this at startup). ReShade then
    # unloads the add-on and loads it again.
    @{ Args = @('--reload'); Name = 'Offline early device test' }
    @{ Args = @('--vr', '--screen-t0'); Name = 'Offline VR screen-in-t0 variant test' }
    # Something in front of the screen (a hand, the yoke), in VR at its own spot in each eye, with the depth as the sim gives
    # it there (one of the two calls gets both eyes' depth in one texture): the fix must leave it to the upscaler in each eye.
    @{ Args = @('--occluder'); Name = 'Offline occlusion test' }
    @{ Args = @('--vr', '--occluder'); Name = 'Offline VR occlusion test' }
    # Screen textures identified by descriptor tracking only (how AMD/Intel GPUs run).
    @{ Args = @('--track'); Name = 'Offline descriptor tracking test' }
    # A mostly black screen with thin text behind strong glare, large in the view and then small (Fenix A320 upper ECAM).
    @{ Args = @('--zoom-out'); Name = 'Offline zoomed out test' }
    # The passes without 64-bit integers and double precision (GPUs that don't have them, or whose driver refuses them).
    @{ Args = @('--plain'); Name = 'Offline plain passes test' }
    @{ Args = @('--fsr', '--plain'); Name = 'Offline FSR plain passes test' }
    @{ Args = @('--vr', '--plain'); Name = 'Offline VR plain passes test' }
    @{ Args = @('--zoom-out', '--plain'); Name = 'Offline zoomed out plain passes test' }
    @{ Args = @('--painted', '--plain'); Name = 'Offline painted screen plain passes test' }
    @{ Args = @('--painted', '--rov', '--source', '--alpha', '--amber', '--mild-sun', '--plain'); Name = 'Offline amber painted decal in mild sun plain passes test' }
    # The passes still compiling when the first screens are drawn (they compile in the background).
    @{ Args = @('--late'); Name = 'Offline late passes test' }
    # The performance test (its thread, its numbers, the fix as it was afterwards).
    @{ Args = @('--performance'); Name = 'Offline performance test' }
    # A long session: heaps and screen textures made and destroyed by the thousand while other threads copy descriptors.
    @{ Args = @('--sizes'); Name = 'Offline render size changes test' }
    @{ Args = @('--churn'); Name = 'Offline long session test' }
    @{ Args = @('--churn', '--track'); Name = 'Offline long session descriptor tracking test' }
    # 64-byte descriptors (Intel's newer GPUs; here Windows' software GPU), found by their bytes and by tracking.
    @{ Args = @('--warp'); Name = 'Offline 64-byte descriptor test' }
    @{ Args = @('--warp', '--track'); Name = 'Offline 64-byte descriptor tracking test' }
    # A virtual painting drawn by a translucent material the fix doesn't know (Fenix A320 readouts, "FCU readouts: New").
    @{ Args = @('--painted'); Name = 'Offline painted screen test' }
    @{ Args = @('--painted', '--track'); Name = 'Offline painted screen descriptor tracking test' }
    @{ Args = @('--painted', '--depthless'); Name = 'Offline painted screen without depth test' }
    # The same as a decal with no render target, written through a rasterizer-ordered UAV (how the sim draws those readouts).
    @{ Args = @('--painted', '--rov'); Name = 'Offline painted decal test' }
    # The painting drawn every frame from a copy of a gauge, both black again before the upscaler (the Fenix A320's readouts):
    # the fix must copy the painting while the decal reads it.
    @{ Args = @('--painted', '--rov', '--source'); Name = 'Offline painted decal from a gauge test' }
    # The same with the painting's picture in alpha only, its colour black: the alpha is black laid over the lit backing,
    # the digits are where it is low (how the Fenix's readouts painting holds it). In colour on the first frame, which
    # the fix must not take for good; lit across by a shadow edge, as the sun lights the Fenix's FCU.
    @{ Args = @('--painted', '--rov', '--source', '--alpha'); Name = 'Offline painted decal in alpha only test' }
    # The same with the painting made anew near the end, as the Fenix makes its readouts painting anew every few seconds to a
    # minute: the fix must read the new one in alpha only at once, not leave it to the upscaler until it finds that out again.
    @{ Args = @('--painted', '--rov', '--source', '--alpha', '--recreate'); Name = 'Offline painted decal made anew test' }
    # The same tinted amber by its material, as the Fenix's readouts are: one gain for all channels can't explain that
    # picture well, so the fix must score it per channel or leave a good match to the upscaler.
    @{ Args = @('--painted', '--rov', '--source', '--alpha', '--amber'); Name = 'Offline amber painted decal test' }
    # Strong sun on the readout, the panel under it sunlit across a shadow edge (the Fenix's FCU and clock in the sun), the
    # readout scrolling on while the upscaler trails it: the fix must keep drawing it and be far better than the trail.
    @{ Args = @('--painted', '--rov', '--source', '--alpha', '--sun'); Name = 'Offline painted decal in strong sun test' }
    # The same in milder sun, amber: the readout still matches well enough to be drawn (the Fenix's FCU and clock in part
    # sun), and it must not flicker more than a little beyond the upscaler's picture (its shadows shimmered when its glass
    # layer was taken afresh every frame).
    @{ Args = @('--painted', '--rov', '--source', '--alpha', '--amber', '--mild-sun'); Name = 'Offline amber painted decal in mild sun test' }
    # A painted readout drawn only where its content changed lately (it is a lit material the brightness match can only
    # approximate; still, the upscaler's picture of it is right): the upscaler's while still, drawn while it changes and for
    # the hold after, then faded back. The other painted runs draw it in every frame, to test how it is drawn.
    @{ Args = @('--painted', '--rov', '--source', '--alpha', '--gated'); Name = 'Offline painted decal drawn where it changed test' }
    @{ Args = @('--fsr', '--vr', '--track'); Name = 'Offline FSR VR descriptor tracking test' }
    # Another mod (the RTX 40 MFG unlock) has redirected DLSS evaluate in a way that can't be hooked directly.
    @{ Args = @('--hotpatch'); Name = 'Offline redirected DLSS test' }
    # OptiScaler answers the sim's DLSS (or FSR) with FSR from its own FidelityFX files (AMD GPUs, or FSR chosen in OptiScaler).
    @{ Args = @('--fsr', '--optiscaler-fsr'); Name = 'Offline OptiScaler FSR test' }
    @{ Args = @('--fsr', '--optiscaler-fsr', '--vr'); Name = 'Offline OptiScaler FSR VR test' }
    # DLSS selected in the sim, OptiScaler answers it with FSR (AMD GPUs, or FSR chosen in OptiScaler on NVIDIA).
    @{ Args = @('--ngx-proxy'); Name = 'Offline DLSS answered by OptiScaler test' }
    @{ Args = @('--ngx-proxy', '--vr'); Name = 'Offline DLSS answered by OptiScaler VR test' }
    # Another mod (RenoDX's DLSS add-on) runs an extra DLSS pass at the same render size first: the fix goes on the sim's own.
    @{ Args = @('--extra-pass'); Name = 'Offline extra DLSS pass test' }
    # A scene thousands of times brighter (FSR on AMD GPUs: the Fenix A320's tablet in daylight at 1500 to 3000).
    @{ Args = @('--bright'); Name = 'Offline bright scene test' }
    @{ Args = @('--fsr', '--vr', '--bright'); Name = 'Offline bright scene FSR VR test' }
    # The passes over the whole picture, not only over the tiles that hold screens (no indirect dispatch; as for a capture).
    @{ Args = @('--whole-picture'); Name = 'Offline whole picture test' }
    @{ Args = @('--vr', '--whole-picture'); Name = 'Offline VR whole picture test' }
    # The upscaler run three times per frame into the same output (another mod's doing): the fix must be on the last.
    @{ Args = @('--fg-repeat'); Name = 'Offline frame generation repeat test' }
    # DLSS Frame Generation's own calls, as Streamline makes them: the upscaler's parameters, another handle and command list.
    @{ Args = @('--fg-calls'); Name = 'Offline frame generation calls test' }
    @{ Args = @('--fg-calls', '--fg-unknown'); Name = 'Offline frame generation calls (handles not known) test' }
    # OptiScaler answers the sim's FSR with DLSS inside the FSR dispatch: the fix must be drawn once per view.
    @{ Args = @('--fsr', '--vr', '--nested'); Name = 'Offline nested upscaler VR test' }
    # The screen capture tool writes its pictures (and what the brightness match read); the capture folders it makes are
    # removed afterwards.
    @{ Args = @('--motion', '--only', 'still-edges-on', '--capture'); Name = 'Offline screen capture test' }
)
# The standalone as winmm.dll runs the first three cases: only how it is loaded differs.
$hosts = @(@{ Folder = 'test'; Name = 'dxgi.dll' }, @{ Folder = 'test-winmm'; Name = 'standalone as winmm.dll'; Cases = 3 },
    @{ Folder = 'test-addon'; Name = 'ReShade add-on' }, @{ Folder = 'test-winmm-reshade'; Name = 'standalone as winmm.dll under ReShade' },
    @{ Folder = 'test-both'; Name = 'ReShade add-on with the standalone installed too' }) |
    Where-Object { Test-Path -LiteralPath (Join-Path $build "$($_.Folder)\FlightSimulator2024.exe") }
if (-not $hosts) { throw 'No test host: build with scripts\build.ps1 -Test first' }
foreach ($testHost in $hosts) {
    Write-Host "== $($testHost.Name) (build\$($testHost.Folder))"
    Push-Location (Join-Path $build $testHost.Folder)
    try {
        foreach ($case in $(if ($testHost.Cases) { $cases | Select-Object -First $testHost.Cases } else { $cases })) {
            $arguments = $case.Args
            & .\FlightSimulator2024.exe @arguments
            if ($LASTEXITCODE) { throw "$($case.Name) failed with the $($testHost.Name) ($LASTEXITCODE)" }
        }
        Get-ChildItem -Filter 'glass-capture-*' | Remove-Item -Recurse -Force
    } finally { Pop-Location }
}
if (-not ($hosts | Where-Object { $_.Folder -eq 'test-addon' })) { Write-Warning 'The ReShade add-on was not tested (no build\test-addon: see scripts\build.ps1 -ReShadeDll)' }
