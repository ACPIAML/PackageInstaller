$ErrorActionPreference = 'Stop'
$sdk = 'C:\WINCE700'
$tools = "$sdk\sdk\bin\i386"
$env:Path = "$tools\arm;$tools;$env:Path"
Push-Location -LiteralPath $PSScriptRoot
try {
    & "$tools\arm\link.exe" /lib /nologo /machine:THUMB /def:runtime.def /out:installer-runtime.lib
    if ($LASTEXITCODE -ne 0) { throw 'Import library build failed.' }
    & "$tools\arm\cl.exe" /nologo /W4 /TC /c /O1 /GS- /Zl /DUNDER_CE=700 /D_WIN32_WCE=0x700 /DUNICODE /D_UNICODE /DWIN32_NO_OLE "/I$sdk\public\common\sdk\inc" package_install.c archive.c
    if ($LASTEXITCODE -ne 0) { throw 'Compilation failed.' }
    & "$tools\arm\link.exe" /nologo /machine:THUMB /subsystem:windowsce,7.00 /entry:PackageInstallEntry /nodefaultlib /out:package-install.exe package_install.obj archive.obj "$sdk\public\common\exp\lib\ARMV7\retail\coredll.lib" installer-runtime.lib
    if ($LASTEXITCODE -ne 0) { throw 'Linking failed.' }
} finally {
    Pop-Location
}

