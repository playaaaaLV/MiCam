# Builds MiCam (Release, x64) with the installed Visual Studio, runs the tests and collects the result in .\release
# With -Iscc, the path of the Inno Setup compiler, also makes the installer in .\dist
param([switch]$SkipTests, [string]$Iscc)
$root = $PSScriptRoot
$vcvars = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $vcvars) { throw "Visual Studio with C++ tools not found" }
$build = Join-Path $env:TEMP 'MiCam-build'
cmd /c "call `"$($vcvars.FullName)`" >nul 2>&1 && cmake -S `"$root`" -B `"$build`" -G Ninja -DCMAKE_BUILD_TYPE=Release 2>&1 && cmake --build `"$build`" 2>&1"
if ($LASTEXITCODE -ne 0) { throw "Build failed" }
if (-not $SkipTests) {
    $parts = foreach ($t in 'ciphers', 'cloud', 'snap', 'udp', 'tcp') {
        $p = Start-Process (Join-Path $build 'tests.exe') $t -PassThru -NoNewWindow
        $null = $p.Handle  # keeps ExitCode readable
        $p
    }
    $parts | Wait-Process
    if ($parts | Where-Object ExitCode -ne 0) { throw "Tests failed" }
}
$release = Join-Path $root 'release'
if (Test-Path $release) {  # nothing stale gets into the installer
    # The program first: it cannot be deleted while it runs. Not the folders: a sync program may hold them.
    Get-ChildItem $release -Recurse -File | Sort-Object { $_.Extension -ne '.exe' } | Remove-Item -Force -ErrorAction Stop
}
New-Item -ItemType Directory -Force $release | Out-Null
Copy-Item (Join-Path $build 'MiCam.exe') $release -Force -ErrorAction Stop
Copy-Item (Join-Path $root 'ui') $release -Recurse -Force
Copy-Item (Join-Path $root 'third_party\webview2\LICENSE.txt') (Join-Path $release 'WebView2-LICENSE.txt') -Force
Copy-Item (Join-Path $root 'third_party\go2rtc\LICENSE') (Join-Path $release 'go2rtc-LICENSE.txt') -Force
if ($Iscc) {
    $version = (Get-Item (Join-Path $release 'MiCam.exe')).VersionInfo.FileVersion -replace '(\.0){1,2}$'
    # Made outside the project: a sync program may hold a file that is still being written there.
    & $Iscc /Qp "/DAppVersion=$version" "/O$build" (Join-Path $root 'setup\MiCam.iss')
    if ($LASTEXITCODE -ne 0) { throw "Inno Setup failed" }
    $dist = New-Item -ItemType Directory -Force (Join-Path $root 'dist')
    Copy-Item (Join-Path $build "MiCam-$version-x64-Setup.exe") $dist -Force -ErrorAction Stop
}
Write-Host "Done: $release"
