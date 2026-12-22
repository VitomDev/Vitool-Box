; Vitool Box installer (Inno Setup 6).
;
; Per-user install without administrator rights. Uninstalling removes Vitool
; Box and its cache, but leaves the apps installed through it in place.
;
; Built by build.ps1, which passes /DBuildDir=<folder with VitoolBox.exe>.

#define AppVersion "1.4.1"
#define AppName "Vitool Box"

#ifndef BuildDir
  #define BuildDir "..\build\app"
#endif

[Setup]
AppId={{E4A7C2D9-5B13-4F86-9C0A-3D8E1F6B2A75}
AppName={#AppName}
AppVerName={#AppName} {#AppVersion}
AppVersion={#AppVersion}
AppPublisher=VitomDev
AppPublisherURL=https://github.com/VitomDev/Vitool-Box
AppSupportURL=https://github.com/VitomDev/Vitool-Box/issues
AppCopyright=Copyright (c) 2026 VitomDev
VersionInfoVersion={#AppVersion}
VersionInfoCompany=VitomDev
VersionInfoDescription={#AppName} - All VitomDev apps in one place Setup
DefaultDirName={localappdata}\Programs\{#AppName}
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
OutputBaseFilename=VitoolBoxSetup
SetupIconFile=..\assets\vitoolbox.ico
UninstallDisplayIcon={app}\VitoolBox.exe
UninstallDisplayName={#AppName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
LicenseFile=..\LICENSE
CloseApplications=yes

[Messages]
; Shown above the license on the wizard's license page.
LicenseLabel3=Vitool Box is free and open source. If you paid for it, you were scammed: the official download is only at github.com/VitomDev. Please read the license below and accept it to continue.

[Files]
; The UI goes to a folder of its own and only takes the place of the installed
; one when every file has been copied, right after the executable: a failed
; update leaves the old version whole.
Source: "{#BuildDir}\ui\*"; DestDir: "{app}\ui.new"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\THIRD-PARTY-NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\VitoolBox.exe"; DestDir: "{app}"; Flags: ignoreversion; BeforeInstall: KeepOldExecutable; AfterInstall: SwapUi

[InstallDelete]
Type: filesandordirs; Name: "{app}\ui.new"

[Registry]
; "Start with Windows" is turned on by Vitool Box on its first run (and from its settings).
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "Vitool Box"; Flags: uninsdeletevalue dontcreatekey

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\VitoolBox.exe"

[Run]
Filename: "{app}\VitoolBox.exe"; Description: "Launch {#AppName}"; Flags: nowait postinstall skipifsilent; Check: CanOpen
; A silent install is an update started from Vitool Box itself: reopen it.
Filename: "{app}\VitoolBox.exe"; Flags: nowait; Check: CanReopen

[UninstallDelete]
Type: filesandordirs; Name: "{app}\ui"
; Left behind by an update of Vitool Box itself.
Type: filesandordirs; Name: "{app}\ui.new"
Type: filesandordirs; Name: "{app}\ui.old"
Type: files; Name: "{app}\VitoolBox.exe.old"
Type: files; Name: "{app}\VitoolBox.exe.copy"
Type: filesandordirs; Name: "{localappdata}\{#AppName}"

[Code]
var
  UiFailed: Boolean;

// Something (an antivirus, a WebView2 that is still closing) can hold a folder
// for a moment.
function RenameFolder(const Source, Target: String): Boolean;
var
  Attempts: Integer;
begin
  Attempts := 0;
  Result := RenameFile(Source, Target);
  while not Result and (Attempts < 50) do
  begin
    Sleep(100);
    Attempts := Attempts + 1;
    Result := RenameFile(Source, Target);
  end;
end;

// A Vitool Box that updates itself has already renamed its executable to
// ".old", and this copy fails because it is running. In a normal install
// nobody has.
procedure KeepOldExecutable;
var
  Current: String;
begin
  Current := ExpandConstant('{app}\VitoolBox.exe');
  if FileExists(Current) then CopyFile(Current, Current + '.old', False);
end;

// The new executable only works with the new UI. Vitool Box 1.4.1 and older
// don't put the old one back by themselves once there is a new one.
procedure GoBackToOldVersion;
var
  Current: String;
begin
  Current := ExpandConstant('{app}\VitoolBox.exe');
  if FileExists(Current + '.old') and DeleteFile(Current) then
    if not RenameFile(Current + '.old', Current) then
      CopyFile(Current + '.old', Current, False);
  SuppressibleMsgBox('The "ui" folder of Vitool Box could not be replaced. Quit Vitool Box and install it again.', mbError, MB_OK, IDOK);
end;

// An exception here would not make Setup fail: UiFailed does, so an update
// started by Vitool Box goes back to the old version.
procedure SwapUi;
var
  Current: String;
begin
  UiFailed := True;
  Current := ExpandConstant('{app}\ui');
  if DirExists(Current) then
    if not RenameFolder(Current, Current + '.old') then
    begin
      GoBackToOldVersion;
      Exit;
    end;
  if not RenameFolder(Current + '.new', Current) then
  begin
    RenameFolder(Current + '.old', Current);
    GoBackToOldVersion;
    Exit;
  end;
  UiFailed := False;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  App: String;
begin
  App := ExpandConstant('{app}\');
  if CurStep = ssInstall then
  begin
    // An earlier Setup that was cut short in the middle of SwapUi left no
    // "ui". Put it back before anything is deleted or copied.
    if DirExists(App + 'ui') then
      DelTree(App + 'ui.old', True, True, True)
    else if DirExists(App + 'ui.old') then
      RenameFolder(App + 'ui.old', App + 'ui');
  end
  else if (CurStep = ssPostInstall) and not UiFailed then
  begin
    DelTree(App + 'ui.old', True, True, True);
    DeleteFile(App + 'VitoolBox.exe.old');   // still running in an update: the new one deletes it
  end;
end;

function GetCustomSetupExitCode: Integer;
begin
  Result := 0;
  if UiFailed then Result := 20;
end;

function CanOpen: Boolean;
begin
  Result := not UiFailed;
end;

function CanReopen: Boolean;
begin
  Result := WizardSilent and not UiFailed;
end;

// Vitool Box quits right after starting its own update; wait for it to be
// gone so its files can be replaced.
function InitializeSetup: Boolean;
var
  Attempts: Integer;
begin
  Attempts := 0;
  while CheckForMutexes('VitomDev.VitoolBox.SingleInstance') and (Attempts < 100) do
  begin
    Sleep(100);
    Attempts := Attempts + 1;
  end;
  // Give the process a moment to exit after releasing the mutex.
  Sleep(500);
  Result := True;
end;

// Vitool Box quits when its window gets this message (kQuitMessage in
// hub_window.h), unless it is installing something or restoring settings.
function CloseRunningVitoolBox: Boolean;
var
  Window: HWND;
  Attempts: Integer;
begin
  Result := True;
  Window := FindWindowByClassName('VitomDev.VitoolBox');
  if Window = 0 then Exit;
  PostMessage(Window, 32779 { WM_APP + 11 }, 0, 0);
  Attempts := 0;
  while (FindWindowByClassName('VitomDev.VitoolBox') <> 0) and (Attempts < 50) do
  begin
    Sleep(100);
    Attempts := Attempts + 1;
  end;
  Result := FindWindowByClassName('VitomDev.VitoolBox') = 0;
  // Give the process a moment to exit and its WebView2 to let go of the cache.
  if Result then Sleep(1500);
end;

function InitializeUninstall: Boolean;
begin
  Result := CloseRunningVitoolBox;
  if not Result then
    SuppressibleMsgBox('Vitool Box is still working. Wait until it finishes, or quit it from its icon next to the clock, and uninstall it again.', mbError, MB_OK, IDOK);
end;
