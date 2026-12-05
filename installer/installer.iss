#ifndef Customer
  #define Customer "Customer"
#endif

[Setup]
AppId={{B7C1A6E2-5D3F-4E8A-9C21-0A1B2C3D4E5F}
AppName=PlaylinkReceivr
AppVersion=1.0.0
AppPublisher=Playlink
DefaultDirName={code:GetObsDir}
DirExistsWarning=no
UsePreviousAppDir=no
AppendDefaultDirName=no
PrivilegesRequired=admin
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist
OutputBaseFilename=PlaylinkReceivr-Setup-{#Customer}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern

[Files]
Source: "..\stage\obs-plugins\64bit\playlinkreceivr.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion
Source: "..\stage\data\obs-plugins\playlinkreceivr\*"; DestDir: "{app}\data\obs-plugins\playlinkreceivr"; Flags: ignoreversion recursesubdirs createallsubdirs

[Code]
function GetObsDir(Param: String): String;
var P: String;
begin
  if RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', P) then
    Result := P
  else
    Result := ExpandConstant('{commonpf64}\obs-studio');
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if CurPageID = wpSelectDir then
    if not FileExists(ExpandConstant('{app}\bin\64bit\obs64.exe')) then
    begin
      MsgBox('OBS Studio was not found in this folder. Please select the OBS install folder.', mbError, MB_OK);
      Result := False;
    end;
end;
