; SPDX-License-Identifier: BSD-3-Clause
;
; OpenSOF Audio setup (.exe), built by CI with Inno Setup 6:
;   ISCC /DAppVersion=1.1.0.30 /DPackageDir=..\package installer\opensof.iss
;
; It copies the driver package to Program Files and runs install.ps1 from
; there, which does the actual work (hardware checks, test signing,
; certificate, driver). Exit codes of install.ps1 are documented in it.

#ifndef AppVersion
  #define AppVersion "0.0.0.0"
#endif
#ifndef PackageDir
  #define PackageDir "..\package"
#endif

[Setup]
AppId={{8C2F5B4E-3D7A-4E61-9B0C-6A1E2F4D7C93}
AppName=OpenSOF Audio
AppVersion={#AppVersion}
AppVerName=OpenSOF Audio {#AppVersion}
AppPublisher=OpenSOF Project
AppPublisherURL=https://github.com/bigbigrat18/opensof-audio
AppSupportURL=https://github.com/bigbigrat18/opensof-audio/issues
VersionInfoVersion={#AppVersion}
DefaultDirName={autopf}\OpenSOF Audio
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64
ArchitecturesInstallIn64BitMode=x64
OutputDir=..\out
OutputBaseFilename=OpenSOF-Audio-Setup-{#AppVersion}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
LicenseFile={#PackageDir}\opensofaudio\LICENSE
InfoBeforeFile=before-install.txt
UninstallDisplayName=OpenSOF Audio
CloseApplications=no
SetupLogging=yes

[Tasks]
Name: "coolstar"; Description: "Download and install CoolStar's free audio bus, DA7219 and MAX98357A drivers if they're missing (needs internet)"

[Files]
Source: "{#PackageDir}\*"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion

[Icons]
Name: "{autoprograms}\OpenSOF Audio diagnostics"; Filename: "powershell.exe"; \
  Parameters: "-NoProfile -NoExit -ExecutionPolicy Bypass -File ""{app}\diag.ps1"""; WorkingDir: "{app}"
Name: "{autoprograms}\OpenSOF Audio install log"; Filename: "{win}\notepad.exe"; \
  Parameters: """{app}\install.log"""

[UninstallRun]
Filename: "powershell.exe"; \
  Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\uninstall.ps1"""; \
  Flags: runhidden waituntilterminated; RunOnceId: "RemoveDriver"

[UninstallDelete]
Type: files; Name: "{app}\install.log"

[Code]
var
  RestartNeeded: Boolean;
  LogStarted: Boolean;

function RunScript(const Extra: String): Integer;
var
  Params, Redirect: String;
  Code: Integer;
begin
  Params := '/c powershell.exe -NoProfile -ExecutionPolicy Bypass -File "' + ExpandConstant('{app}\install.ps1') +
            '" -Quiet ' + Extra;
  if LogStarted then
    Redirect := ' >> "'
  else
    Redirect := ' > "';
  LogStarted := True;
  Params := Params + Redirect + ExpandConstant('{app}\install.log') + '" 2>&1';
  if not Exec(ExpandConstant('{cmd}'), Params, ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, Code) then
    Code := 1;
  Result := Code;
end;

procedure Fail(const Text: String);
begin
  MsgBox(Text + #13#10#13#10 + 'Details: ' + ExpandConstant('{app}\install.log'), mbError, MB_OK);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
begin
  if CurStep <> ssPostInstall then
    Exit;
  // 1) CoolStar's free bus, codec and amp drivers first, 2) then OpenSOF
  if WizardIsTaskSelected('coolstar') then begin
    WizardForm.StatusLabel.Caption := 'Downloading and installing CoolStar''s free audio drivers...';
    RunScript('-CoolStarOnly');
  end;
  WizardForm.StatusLabel.Caption := 'Installing the OpenSOF audio driver...';
  Code := RunScript('-NoCoolStar');
  if Code = 11 then begin
    if MsgBox('This Chromebook doesn''t have the DA7219 codec + MAX98357A amp this driver is tested with.' + #13#10#13#10 +
              'Install anyway? You will most likely get no sound.',
              mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
      Code := RunScript('-NoCoolStar -Force');
  end;
  case Code of
    0: ;
    3010: RestartNeeded := True;
    10: Fail('No supported audio DSP was found.' + #13#10#13#10 +
             'CoolStar''s free audio bus driver (sklhdaudbus) isn''t installed and couldn''t be downloaded ' +
             '(check the internet connection and the log), or this Chromebook isn''t supported yet: only ' +
             'Gemini Lake Chromebooks are.');
    11: Fail('Not installed: this Chromebook doesn''t have the DA7219 codec + MAX98357A amp.');
    12: Fail('Windows test signing is off and can''t be turned on because Secure Boot is enabled.' + #13#10#13#10 +
             'Turn Secure Boot off in the firmware setup (see the install guide), then run this setup again.');
    13: Fail('Installing the driver failed. Run diag.ps1 from ' + ExpandConstant('{app}') +
             ' and open an issue on GitHub with its output.');
  else
    Fail('The driver install stopped with code ' + IntToStr(Code) + '.');
  end;
end;

function NeedRestart(): Boolean;
begin
  Result := RestartNeeded;
end;
