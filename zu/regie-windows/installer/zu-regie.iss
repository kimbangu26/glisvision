; Installateur de Zu Régie v0.3.14 (Inno Setup 6).
; Compilation : ISCC.exe /DBuildDir=<dossier de zu_regie.exe> zu-regie.iss
; - installe dans Program Files\Zu\Régie, raccourcis menu Démarrer et bureau ;
; - ouvre le pare-feu Windows (réseaux privés) en UDP 7401 et 7403 pour zu_regie.exe ;
; - enregistrements : Vidéos\Zu ; journal : %LOCALAPPDATA%\Zu\zu_regie.log.

#ifndef BuildDir
  #define BuildDir "..\..\..\..\build-regie"
#endif
#define AppVersion "0.3.14"

[Setup]
AppId={{6E1B5D0A-2C7F-4E0B-9A51-5A3F2D7C9B10}
AppName=Zu Régie
AppVersion={#AppVersion}
AppPublisher=GLIS VISION
DefaultDirName={autopf}\Zu\Régie
DefaultGroupName=Zu
DisableProgramGroupPage=yes
OutputBaseFilename=Zu-Regie-{#AppVersion}-installation
OutputDir=output
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
PrivilegesRequired=admin
WizardStyle=modern
UninstallDisplayName=Zu Régie {#AppVersion}
UninstallDisplayIcon={app}\zu_regie.exe

[Languages]
Name: "fr"; MessagesFile: "compiler:Languages\French.isl"

[Tasks]
Name: "desktopicon"; Description: "Créer un raccourci sur le bureau"; GroupDescription: "Raccourcis :"

[Files]
Source: "{#BuildDir}\zu_regie.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; DestName: "LISEZMOI.txt"; Flags: ignoreversion

[Icons]
Name: "{group}\Zu Régie"; Filename: "{app}\zu_regie.exe"
Name: "{group}\Enregistrements Zu"; Filename: "{userdocs}\..\Videos\Zu"
Name: "{group}\Désinstaller Zu Régie"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Zu Régie"; Filename: "{app}\zu_regie.exe"; Tasks: desktopicon

[Run]
; Pare-feu : les téléphones se connectent en SRT (UDP) sur 7401 (flux principal) et 7403 (proxy).
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Zu Régie"""; Flags: runhidden; StatusMsg: "Configuration du pare-feu…"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Zu Régie"" dir=in action=allow program=""{app}\zu_regie.exe"" protocol=UDP localport=7401,7403 profile=private,domain"; Flags: runhidden
; Écrans distants (Monitor / Télécommande) : page web sur TCP 7480.
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Zu Régie"" dir=in action=allow program=""{app}\zu_regie.exe"" protocol=TCP localport=7480 profile=private,domain"; Flags: runhidden
Filename: "{app}\zu_regie.exe"; Description: "Lancer Zu Régie"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Zu Régie"""; Flags: runhidden; RunOnceId: "ZuFirewall"
