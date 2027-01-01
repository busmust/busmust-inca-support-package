# SPDX-License-Identifier: Apache-2.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BMAPIIncludeDirectory,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$MSBuildPath
)
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$source=Split-Path -Parent $PSScriptRoot
$output=[IO.Path]::GetFullPath($OutputDirectory).TrimEnd('\','/')
# Build-Native validates output ownership, SDK inputs and both arches.
$arguments=@{BMAPIIncludeDirectory=$BMAPIIncludeDirectory;OutputDirectory=$output}
if($MSBuildPath){$arguments.MSBuildPath=$MSBuildPath}
& (Join-Path $source 'Build-Native.ps1') @arguments
if(-not $MSBuildPath) {
    $command=Get-Command MSBuild.exe -ErrorAction SilentlyContinue
    if($command){$MSBuildPath=$command.Source}
    else {
        $vswhere=Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
        $MSBuildPath=@(& $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe')[0]
    }
}
$MSBuildPath=(Resolve-Path -LiteralPath $MSBuildPath).Path
$sdk=(Resolve-Path -LiteralPath $BMAPIIncludeDirectory).Path
$results=@()
foreach($arch in @('Win32','x64')) {
    $runtime=Join-Path $output $arch
    $legacy=Join-Path $runtime 'without-cancel-write'
    $null=New-Item -ItemType Directory -Path $legacy
    foreach($role in @('Mock','Probe','LegacyMock')) {
        $intermediate=Join-Path $output ('test-obj/'+$arch+'/'+$role)
        $log=Join-Path $output ($arch+'-'+$role+'.log')
        $mock=if($role -eq 'Probe'){'false'}else{'true'}
        $legacyMock=$role -eq 'LegacyMock'
        $destination=if($legacyMock){$legacy}else{$runtime}
        & $MSBuildPath (Join-Path $PSScriptRoot 'NativeRegression.vcxproj') '/nologo' '/t:Rebuild' '/m:2' '/p:Configuration=Release' ("/p:Platform=$arch") ("/p:BuildMock=$mock") ("/p:WithoutCancelWrite=$legacyMock") ("/p:BMAPIIncludeDirectory=$sdk") ("/p:OutDir=$destination\") ("/p:IntDir=$intermediate\") '/fileLogger' ("/fileLoggerParameters:LogFile=$log;Encoding=UTF-8;Verbosity=normal")
        if($LASTEXITCODE -ne 0){throw "Test build failed: $arch/$role; see $log"}
    }
    Get-ChildItem -LiteralPath $runtime -File -Filter 'BMJ253*' |
        Where-Object { $_.Extension -eq '.dll' -or $_.Name -eq 'BMJ2534Config.exe' } |
        Copy-Item -Destination $legacy
    $stdout=Join-Path $output ($arch+'-regression.txt')
    $stderr=Join-Path $output ($arch+'-regression-error.txt')
    # No visible console is needed for automated tests.
    $process=Start-Process -FilePath (Join-Path $runtime 'NativeRegression.exe') -ArgumentList '--check-legacy-runtime' -WorkingDirectory $runtime -WindowStyle Hidden -RedirectStandardOutput $stdout -RedirectStandardError $stderr -PassThru
    # Windows PowerShell needs a retained process handle to read the exit code after exit.
    $null=$process.Handle
    if(-not $process.WaitForExit(120000)) {
        $process.Kill();$process.WaitForExit();throw "Exact mock-only regression child timed out: $arch; logs retained."
    }
    if($process.ExitCode -ne 0){throw "Regression failed: $arch; see $stdout and $stderr"}
    if($arch -eq 'Win32') {
        $bridge=Join-Path $runtime 'J2534IncaBridge.dll'
        [IO.File]::Copy((Join-Path $runtime 'BMJ25332.dll'),$bridge,$false)
        try {
            foreach($mode in 'ordinary','managed','invalid','ordinary-after') {
                $probe=Start-Process -FilePath (Join-Path $runtime 'NativeRegression.exe') -ArgumentList '--session',$mode -WorkingDirectory $runtime -WindowStyle Hidden -RedirectStandardOutput "$output/session-$mode.txt" -RedirectStandardError "$output/session-$mode-error.txt" -PassThru
                $null=$probe.Handle
                if(!$probe.WaitForExit(15000)){$probe.Kill();$probe.WaitForExit();throw "Session timeout: $mode"}
                if($probe.ExitCode -ne 0){throw "Session regression failed: $mode"}
            }
        } finally { Remove-Item -LiteralPath $bridge }
    }
    $registrationArch=if($arch -eq 'Win32'){'x86'}else{'x64'}
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'Test-ProviderRegistration.ps1') -Architecture $registrationArch -RuntimeDirectory $runtime
    if($LASTEXITCODE -ne 0){throw "Registration regression failed: $arch"}
    $results += [pscustomobject]@{Architecture=$arch;Result='PASS';Stdout=$stdout;Stderr=$stderr}
}
# Verify delivery of the same direct-load binaries used for the native I/O tests.
$fixture=Join-Path $output ('test-package-'+[guid]::NewGuid().ToString('N'))
$null=New-Item -ItemType Directory -Path $fixture
try {
    $licence=New-Item -ItemType Directory -Path (Join-Path $fixture 'licenses/BMAPI') -Force
    'Test double only' | Set-Content -LiteralPath (Join-Path $licence.FullName 'LICENSE')
    $package=Join-Path $fixture 'mock'
    & (Join-Path $source 'Build-SupportPackage.ps1') -RuntimeRoot $output -LicensingRoot $fixture -OutputDirectory $package -CreateZip | Out-Null
    $unpacked=Join-Path $fixture 'unpacked'
    [IO.Compression.ZipFile]::ExtractToDirectory($package+'.zip',$unpacked)
    $payload=Join-Path $unpacked 'payload.json'
    $manifest=Get-Content -Raw -LiteralPath $payload -Encoding utf8 | ConvertFrom-Json
    $files=$manifest.Files
    foreach($core in @('runtime/x86/BMJ25332.dll','runtime/x64/BMJ2534.dll')) {
        $arch=if($core -like 'runtime/x86/*'){'Win32'}else{'x64'}
        $tested=Join-Path (Join-Path $output $arch) ([IO.Path]::GetFileName($core))
        $expected=(Get-FileHash -LiteralPath $tested -Algorithm SHA256).Hash
        $record=@($files | Where-Object Path -eq $core)
        if($record.Count -ne 1 -or $record[0].Sha256 -ne $expected -or
           (Get-FileHash -LiteralPath (Join-Path $unpacked $core) -Algorithm SHA256).Hash -ne $expected) {
            throw "Direct-load 04.04 DLL missing or changed in ZIP or install manifest: $core"
        }
        # A stale on-disk copy must not hide an incomplete upgrade manifest.
        $manifest.Files=@($files | Where-Object Path -ne $core)
        $manifest | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $payload -Encoding utf8
        try {
            & (Join-Path $unpacked 'Manage-SupportPackage.ps1') -Action Plan -InstallRoot (Join-Path $fixture 'install') -NoElevation | Out-Null
            throw "Installer accepted a manifest without $core"
        } catch {
            if($_.Exception.Message -ne "Missing required payload hash: $core"){throw}
        }
        Write-Output "PASS $core matches the tested DLL in ZIP and manifest and is required by the installer"
    }
} finally {
    Remove-Item -LiteralPath $fixture -Recurse -Force
}
[pscustomobject]@{Scope='Software mock only; no physical/INCA acceptance';Results=$results}|ConvertTo-Json -Depth 4|Set-Content -LiteralPath (Join-Path $output 'regression-result.json') -Encoding utf8
Write-Output ('Both architectures passed: '+$output)
