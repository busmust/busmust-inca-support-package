# SPDX-License-Identifier: Apache-2.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('x86','x64')][string]$Architecture,
    [Parameter(Mandatory)][string]$RuntimeDirectory
)
$ErrorActionPreference='Stop'
# Windows PowerShell 5.1 needs the real HKLM on the first data file import.
$null=Import-PowerShellDataFile -LiteralPath (Join-Path $PSScriptRoot '../native/J2534/Providers.psd1')
$view=if($Architecture -eq 'x64'){[Microsoft.Win32.RegistryView]::Registry64}else{[Microsoft.Win32.RegistryView]::Registry32}
$id=[guid]::NewGuid()
$testPath='Software\BUSMUST\J2534Regression\'+$id.ToString()
$user=[Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::CurrentUser,$view)
$root=$user.CreateSubKey($testPath)
$scriptPath=Join-Path $PSScriptRoot '../native/J2534/Register-BMJ2534.ps1'
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class ProviderRegistryFixture {
    [DllImport("advapi32.dll")] public static extern int RegOverridePredefKey(IntPtr key, IntPtr replacement);
}
"@
$machine=[IntPtr](-2147483646)
try {
    $root.SetValue('TestMarker',$id.ToString())
    if([ProviderRegistryFixture]::RegOverridePredefKey($machine,$root.Handle.DangerousGetHandle()) -ne 0){throw 'Cannot isolate HKLM'}
    $test=[Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine,$view)
    try {
        if($test.GetValue('TestMarker') -ne $id.ToString()){throw 'Registry override was not observed'}
        $request=@{Architecture=$Architecture;RuntimeDirectory=$RuntimeDirectory;InstallationId=$id}
        foreach($rev in @('04.04','05.00')) {
            if(-not (& $scriptPath @request -Revision $rev -Action Check).ChangesRequired){throw "Unexpected existing $rev"}
            & $scriptPath @request -Revision $rev -Action Install | Out-Null
            $check=& $scriptPath @request -Revision $rev -Action Check
            if($check.ChangesRequired -or -not (Test-Path -LiteralPath $check.FunctionLibrary)){throw "Incorrect $rev readback"}
        }
        & $scriptPath @request -Revision '05.00' -Action Remove | Out-Null
        if((& $scriptPath Check $Architecture $RuntimeDirectory $id).ChangesRequired){throw 'Legacy positional check could not find the retained 04.04 registration'}
        if(-not (& $scriptPath @request -Revision '05.00' -Action Check).ChangesRequired){throw '05.00 registration remained'}
        & $scriptPath @request -Revision '04.04' -Action Remove | Out-Null
    } finally {$test.Dispose()}
} finally {
    $restored=[ProviderRegistryFixture]::RegOverridePredefKey($machine,[IntPtr]::Zero)
    $root.Dispose()
    if($restored -ne 0){throw 'Cannot restore predefined registry key'}
    $user.DeleteSubKeyTree($testPath,$false)
    $user.Dispose()
}
Write-Output "PASS $Architecture isolated provider install, readback and independent removal"
