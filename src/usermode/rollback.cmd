@echo off
rem SpoofPC rollback shipped in the release archive.
rem The installer writes a machine-specific rollback.cmd next to the exe
rem (exact oemNN.inf name and certificate thumbprint); this one is generic.
setlocal
net session >nul 2>&1
if errorlevel 1 (
  echo Run this script as administrator.
  exit /b 1
)

echo [1/5] Driver packages: find the entry whose Original Name is SpoofCore.inf
pnputil /enum-drivers
echo.
echo     Then delete it: pnputil /delete-driver oemNN.inf /uninstall /force
echo.

echo [2/5] Service
sc stop SpoofCore >nul 2>&1
sc delete SpoofCore >nul 2>&1

echo [3/5] Profile key (seed and active flag)
echo     The key survives pnputil /delete-driver, so a reinstall would keep the
echo     same seed and the same synthetic serial. Delete it for a fresh set.
reg delete "HKLM\SYSTEM\CurrentControlSet\Services\SpoofCore\Parameters" /f >nul 2>&1
echo.

echo [4/5] Certificate
echo     Open certlm.msc and delete the SpoofPC certificate from
echo     Trusted Root Certification Authorities and from Trusted Publishers,
echo     or use: certutil -delstore ROOT ^<thumbprint^>
echo.

echo [5/5] Test signing
bcdedit /set testsigning off

echo Done. Reboot to finish.
pause
