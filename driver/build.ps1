# SPDX-License-Identifier: GPL-2.0-only
# Builds the BDA driver (x64) and, with -Sign, signs it with a test certificate.
# Needs Visual Studio Build Tools 2022 and WDK 10.0.26100. No administrator rights needed.
param([switch]$Sign)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = Join-Path $root 'out'
$obj = Join-Path $out 'obj'
New-Item -ItemType Directory -Force $obj | Out-Null

$kitVersion = '10.0.26100.0'
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10"
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$msvc = (Get-ChildItem "$vs\VC\Tools\MSVC" | Sort-Object Name | Select-Object -Last 1).FullName
$bin = "$msvc\bin\Hostx64\x64"
$inc = "$kit\Include\$kitVersion"
$lib = "$kit\Lib\$kitVersion\km\x64"

& python -B "$root\gen_firmware.py" "$obj\firmware.h"
if ($LASTEXITCODE) { throw 'cannot generate firmware.h' }

$cflags = @('/nologo', '/c', '/kernel', '/W4', '/WX', '/O2', '/GS', '/Gy', '/Zi', '/Zp8', '/Qspectre',
            '/wd4201', '/wd4204', '/wd4214', '/wd4324',
            '/wd5287',   # warning inside the WDK's bdatypes.h
            '/D_AMD64_', '/DAMD64', '/D_WIN64', '/DNTDDI_VERSION=0x0A000008', '/D_WIN32_WINNT=0x0A00',
            '/DWINVER=0x0A00', '/DPOOL_ZERO_DOWN_LEVEL_SUPPORT',
            "/I$inc\km", "/I$inc\shared", "/I$inc\km\crt", "/I$obj", "/I$root\km",
            "/Fo$obj\", "/Fd$obj\xbtvbda.pdb")
& "$bin\cl.exe" @cflags "$root\km\xbtvbda.c" "$root\km\usb.c" "$root\hw\xbhw.c"
if ($LASTEXITCODE) { throw 'compilation failed' }

& "$bin\link.exe" /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:GsDriverEntry /NODEFAULTLIB `
    /MACHINE:X64 /OPT:REF /OPT:ICF /INTEGRITYCHECK /DEBUG "/PDB:$out\xbtvbda.pdb" `
    "/PDBALTPATH:xbtvbda.pdb" "/OUT:$out\xbtvbda.sys" "$obj\xbtvbda.obj" "$obj\usb.obj" "$obj\xbhw.obj" `
    "$lib\ntoskrnl.lib" "$lib\hal.lib" "$lib\usbd.lib" "$lib\usbdex.lib" "$lib\ks.lib" "$lib\ksguid.lib" `
    "$lib\bdasup.lib" "$lib\BufferOverflowFastFailK.lib" "$lib\ntstrsafe.lib"
if ($LASTEXITCODE) { throw 'link failed' }

Copy-Item "$root\km\xbtvbda.inf" $out -Force
"built: $out\xbtvbda.sys"

if (-not $Sign) { return }

# test certificate, in the user's personal store
$subject = 'CN=XbTv test driver'
$cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object Subject -eq $subject | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
        -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(5)
}
Export-Certificate -Cert $cert -FilePath "$out\xbtvbda.cer" | Out-Null

$signtool = "$kit\bin\$kitVersion\x64\signtool.exe"
& $signtool sign /fd SHA256 /sha1 $cert.Thumbprint "$out\xbtvbda.sys"
if ($LASTEXITCODE) { throw 'signing the .sys failed' }
Remove-Item "$out\xbtvbda.cat" -ErrorAction SilentlyContinue
& "$kit\bin\$kitVersion\x86\inf2cat.exe" "/driver:$out" /os:10_x64 /uselocaltime
if ($LASTEXITCODE) { throw 'catalog creation failed' }
& $signtool sign /fd SHA256 /sha1 $cert.Thumbprint "$out\xbtvbda.cat"
if ($LASTEXITCODE) { throw 'signing the catalog failed' }
"signed: $out (certificate $($cert.Thumbprint))"
