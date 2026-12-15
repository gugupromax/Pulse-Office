Unicode true
SetCompressor /FINAL zlib
Name "Pulse"
OutFile "PulseInstaller.exe"
InstallDir "$LOCALAPPDATA\Programs\Pulse\"
RequestExecutionLevel highest
CRCCheck force
ShowInstDetails show
!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "Win\COM.nsh"
!define INSTALL_KEY "Software\PulseWorkbench"
!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!define MUI_PAGE_HEADER_TEXT "选择 Pulse 的安装位置"
!define MUI_DIRECTORYPAGE_TEXT_TOP "默认使用上次安装 Pulse 的位置。安装会直接更新所选目录中的 Pulse 程序文件，保留其他文件。"
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE CheckPage
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_LANGUAGE "SimpChinese"

Var StageDir
Var DirectoryOK
Var RelativeFile

Function .onInit
    StrCmp $INSTDIR "$LOCALAPPDATA\Programs\Pulse" read
    StrCmp $INSTDIR "$LOCALAPPDATA\Programs\Pulse\" read done
 read:
    SetRegView 64
    ReadRegStr $0 HKCU "${INSTALL_KEY}" "InstallLocation"
    Call TryPrevious
    StrCmp $DirectoryOK 1 done
    ReadRegStr $0 HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\{A3F47C2E-9D1B-4E58-8C6A-2B5D0F9E1734}_is1" "InstallLocation"
    Call TryPrevious
    StrCmp $DirectoryOK 1 done
    ; Legacy flat installs can retain only the current user's Start Menu shortcut.
    IfFileExists "$SMPROGRAMS\Pulse.lnk" 0 done
    !insertmacro ComHlpr_CreateInProcInstance ${CLSID_ShellLink} ${IID_IShellLink} r0 ""
    StrCmp $0 0 done
    ${IUnknown::QueryInterface} $0 '("${IID_IPersistFile}",.r1)'
    StrCmp $1 0 release
    ${IPersistFile::Load} $1 '("$SMPROGRAMS\Pulse.lnk",0).r2'
    ${IUnknown::Release} $1 ""
    StrCmp $2 0 0 release
    ${IShellLink::GetPath} $0 '(.r3,${NSIS_MAX_STRLEN},0,4).r2'
    StrCmp $2 0 0 release
    ${GetFileName} "$3" $4
    StrCmp $4 "pulse.exe" 0 release
    ${GetParent} "$3" $5
    Push $0
    StrCpy $0 $5
    Call TryPrevious
    Pop $0
 release:
    ${IUnknown::Release} $0 ""
 done:
    ClearErrors
FunctionEnd

Function TryPrevious
    StrCpy $DirectoryOK 0
    StrCmp $0 "" done
    IfFileExists "$0\pulse.exe" 0 done
    Push $INSTDIR
    StrCpy $INSTDIR $0
    Call CheckDestination
    Pop $0
    StrCmp $DirectoryOK 1 done
    StrCpy $INSTDIR $0
 done:
FunctionEnd

Function CheckDestination
    StrCpy $DirectoryOK 0
    StrLen $0 $INSTDIR
    IntCmp $0 3 done done
    StrCpy $0 $INSTDIR 1 -1
    StrCmp $0 "\" 0 +2
    StrCpy $INSTDIR $INSTDIR -1
    IfFileExists "$INSTDIR\." directory
    IfFileExists "$INSTDIR" done
    Goto ok
 directory:
    System::Call 'kernel32::GetFileAttributesW(w "$INSTDIR") i .r0'
    IntOp $0 $0 & 0x410
    IntCmp $0 16 0 done done
    IfFileExists "$INSTDIR\pulse.exe" 0 empty_check
    IfFileExists "$INSTDIR\app-current.json" 0 flat
    IfFileExists "$INSTDIR\.pulse-files" ok flat
 flat:
    IfFileExists "$INSTDIR\Pulse.Preview.exe" 0 empty_check
    IfFileExists "$INSTDIR\Pulse.Document.exe" 0 empty_check
    IfFileExists "$INSTDIR\pdfium.dll" ok
 empty_check:
    ClearErrors
    FindFirst $0 $1 "$INSTDIR\*.*"
    IfErrors done
 next:
    StrCmp $1 "." advance
    StrCmp $1 ".." advance
    FindClose $0
    Return
 advance:
    FindNext $0 $1
    IfErrors empty next
 empty:
    FindClose $0
 ok:
    StrCpy $DirectoryOK 1
 done:
FunctionEnd

Function CheckPage
    Call CheckDestination
    StrCmp $DirectoryOK 1 done
    MessageBox MB_OK|MB_ICONEXCLAMATION "请选择已安装 Pulse 的目录，或新目录、空目录。"
    Abort
 done:
FunctionEnd

Function PrepareTargetDirectory
    ClearErrors
    IfFileExists "$INSTDIR\$RelativeFile\." existing
    IfFileExists "$INSTDIR\$RelativeFile" unsafe
    CreateDirectory "$INSTDIR\$RelativeFile"
    Return
 existing:
    System::Call 'kernel32::GetFileAttributesW(w "$INSTDIR\$RelativeFile") i .r0'
    IntOp $0 $0 & 0x410
    IntCmp $0 16 done unsafe unsafe
 unsafe:
    SetErrors
 done:
FunctionEnd

Function PublishFile
    ClearErrors
    IfFileExists "$INSTDIR\$RelativeFile" 0 publish
    System::Call 'kernel32::GetFileAttributesW(w "$INSTDIR\$RelativeFile") i .r0'
    IntOp $0 $0 & 0x410
    StrCmp $0 0 0 unsafe
    Rename "$INSTDIR\$RelativeFile" "$StageDir\previous\$RelativeFile"
    IfErrors unsafe
 publish:
    Rename "$StageDir\new\$RelativeFile" "$INSTDIR\$RelativeFile"
    Return
 unsafe:
    SetErrors
FunctionEnd

Function RestoreFile
    IfFileExists "$StageDir\new\$RelativeFile" saved
    Delete "$INSTDIR\$RelativeFile"
 saved:
    IfFileExists "$StageDir\previous\$RelativeFile" 0 done
    Rename "$StageDir\previous\$RelativeFile" "$INSTDIR\$RelativeFile"
 done:
FunctionEnd

Section "Pulse"
    SetShellVarContext current
    Call CheckDestination
    StrCmp $DirectoryOK 1 0 occupied
    System::Call 'kernel32::GetCurrentProcessId() i .r0'
    StrCpy $StageDir "$INSTDIR.pending-$0"
    IfFileExists "$StageDir\." occupied
    ClearErrors
    SetOutPath "$StageDir\new"
    IfErrors error
    File /r "payload\*.*"
    IfErrors error
    SetOutPath "$TEMP"
    IfErrors error
    Call CheckDestination
    StrCmp $DirectoryOK 1 0 occupied
    CreateDirectory "$INSTDIR"
    CreateDirectory "$StageDir\previous"
    IfErrors error
@PARENTS@
@PUBLISH@
@CLEANUP@
    ${GetParameters} $R0
    ClearErrors
    ${GetOptions} $R0 "/NoShortcut" $R1
    IfErrors shortcut done
 shortcut:
    ClearErrors
    SetOutPath "$INSTDIR"
    CreateShortCut "$SMPROGRAMS\Pulse.lnk" "$INSTDIR\pulse.exe"
    IfErrors shortcut_error
    SetRegView 64
    WriteRegStr HKCU "${INSTALL_KEY}" "InstallLocation" "$INSTDIR"
    IfErrors shortcut_error done
 rollback:
@RESTORE@
 error:
    SetErrorLevel 2
    Abort "安装未完成。请退出 Pulse 后重试，并检查目录权限。"
 occupied:
    SetErrorLevel 1
    Abort "请选择已安装 Pulse 的目录，或新目录、空目录。"
 shortcut_error:
    SetErrorLevel 3
    Abort "程序已安装，但未能完成快捷方式或安装位置登记。"
 done:
SectionEnd
