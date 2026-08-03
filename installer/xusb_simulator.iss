; Inno Setup script for the X-USB Simulator.
; Build:  ISCC.exe installer\xusb_simulator.iss
; Produces dist\XUSB-Simulator-Setup.exe

#define AppName "X-USB Simulator"
#define AppVersion "1.0.0"

[Setup]
AppId={{B7E33A21-6C48-4F0D-9A17-52E8F1C0A3D4}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=X-USB Simulator project
DefaultDirName={autopf}\X-USB Simulator
DefaultGroupName=X-USB Simulator
; driver registration writes HKLM and the DLL must live in an admin-only
; location so it cannot be swapped by unprivileged code
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist
OutputBaseFilename=XUSB-Simulator-Setup
Compression=lzma2
SolidCompression=yes
UninstallDisplayIcon={app}\XUSB-Sim-Control.exe
WizardStyle=modern

[Files]
Source: "..\build\x_usb_sim_asio.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\dist\XUSB-Sim-Control.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Tasks]
Name: "desktopicon"; Description: "Create a &desktop shortcut for the control app"; Flags: unchecked

[Icons]
Name: "{group}\XUSB Sim Control"; Filename: "{app}\XUSB-Sim-Control.exe"
Name: "{group}\README"; Filename: "{app}\README.md"
Name: "{group}\Uninstall {#AppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\XUSB Sim Control"; Filename: "{app}\XUSB-Sim-Control.exe"; Tasks: desktopicon

[Run]
Filename: "regsvr32.exe"; Parameters: "/s ""{app}\x_usb_sim_asio.dll"""; StatusMsg: "Registering the ASIO driver..."; Flags: runhidden
Filename: "{app}\XUSB-Sim-Control.exe"; Description: "Launch XUSB Sim Control now"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "regsvr32.exe"; Parameters: "/u /s ""{app}\x_usb_sim_asio.dll"""; Flags: runhidden; RunOnceId: "UnregXUsbSim"

[UninstallDelete]
Type: filesandordirs; Name: "{userappdata}\XUSBSim"
