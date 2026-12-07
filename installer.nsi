Unicode true
RequestExecutionLevel user
ManifestDPIAware true
ManifestSupportedOS all
SetCompressor /SOLID lzma
!include LogicLib.nsh
!include WinVer.nsh
!include x64.nsh
!getdllversion "build\QuickDrawer.exe" appv
!define VERSION "${appv1}.${appv2}.${appv3}"
!define APP "快捷抽屉"
!define EXE "快捷抽屉.exe"
!define ARP "Software\Microsoft\Windows\CurrentVersion\Uninstall\QuickDrawer"
!define RUN "Software\Microsoft\Windows\CurrentVersion\Run"
!define DIR "$LOCALAPPDATA\Programs\QuickDrawer"

Name "${APP}"
Caption "安装快捷抽屉"
UninstallCaption "卸载快捷抽屉"
OutFile "build\QuickDrawer-Setup.exe"
InstallDir "${DIR}"
Icon "QuickDrawer.ico"
UninstallIcon "QuickDrawer.ico"
VIProductVersion "${VERSION}.${appv4}"
VIAddVersionKey /LANG=2052 ProductName "${APP}"
VIAddVersionKey /LANG=2052 CompanyName "QuickDrawer"
VIAddVersionKey /LANG=2052 FileDescription "快捷抽屉安装程序"
VIAddVersionKey /LANG=2052 FileVersion "${VERSION}"
VIAddVersionKey /LANG=2052 LegalCopyright "QuickDrawer contributors"
BrandingText "快捷抽屉 ${VERSION}"
AutoCloseWindow true
ShowInstDetails nevershow
ShowUninstDetails nevershow
Page instfiles
UninstPage uninstConfirm
UninstPage instfiles
LoadLanguageFile "${NSISDIR}\Contrib\Language files\SimpChinese.nlf"
UninstallText "卸载后会停止快捷抽屉，并移除程序和它的登录自启项。你的快捷方式和排列顺序会保留，重新安装后可以继续使用。"

!macro Fail message
    MessageBox MB_ICONSTOP|MB_OK "${message}" /SD IDOK
    SetErrorLevel 1
    Abort
!macroend

!macro InitMaintenance
    SetShellVarContext current
    SetRegView 64
    System::Call 'kernel32::CreateMutexW(p 0, i 0, w "Local\QuickDrawer.Maintenance.9DCA7831") p.r0 ?e'
    Pop $1
    ${If} $0 == 0
    ${OrIf} $1 == 183
        !insertmacro Fail "另一个安装或卸载操作正在进行，请稍后再试。"
    ${EndIf}
!macroend

Function .onInit
    ${IfNot} ${AtLeastWin10}
    ${OrIfNot} ${IsNativeAMD64}
        !insertmacro Fail "此安装包适用于 Windows 10 或 11 的 x64 电脑。"
    ${EndIf}
    !insertmacro InitMaintenance
    StrCpy $INSTDIR "${DIR}"
FunctionEnd

Function un.onInit
    !insertmacro InitMaintenance
    StrCpy $INSTDIR "${DIR}"
FunctionEnd

Section
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File "build\QuickDrawer.exe"
    ClearErrors
    WriteUninstaller "$PLUGINSDIR\Uninstall.exe"
    SetOutPath "$INSTDIR"
    ${If} ${Errors}
        !insertmacro Fail "无法创建安装文件。请检查磁盘空间和当前账户的文件夹权限后重试。"
    ${EndIf}
    ClearErrors
    ExecWait '"$PLUGINSDIR\QuickDrawer.exe" --prepare-upgrade' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        !insertmacro Fail "无法关闭正在运行的快捷抽屉。请在抽屉空白处右键选择退出，再重新安装。"
    ${EndIf}
    ; Replace complete files. Never load user data into the installer.
    System::Call 'kernel32::MoveFileExW(w "$PLUGINSDIR\QuickDrawer.exe", w "$INSTDIR\${EXE}", i 3) i.r0'
    ${If} $0 == 0
        !insertmacro Fail "无法写入快捷抽屉程序。请关闭使用该文件的程序后重新安装。"
    ${EndIf}
    System::Call 'kernel32::MoveFileExW(w "$PLUGINSDIR\Uninstall.exe", w "$INSTDIR\Uninstall.exe", i 3) i.r0'
    ${If} $0 == 0
        !insertmacro Fail "无法写入卸载程序，请重新运行安装包完成安装。"
    ${EndIf}

    ClearErrors
    WriteRegStr HKCU "${ARP}" "DisplayName" "${APP}"
    WriteRegStr HKCU "${ARP}" "DisplayVersion" "${VERSION}"
    WriteRegStr HKCU "${ARP}" "Publisher" "QuickDrawer"
    WriteRegStr HKCU "${ARP}" "DisplayIcon" "$INSTDIR\${EXE}"
    WriteRegStr HKCU "${ARP}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKCU "${ARP}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
    WriteRegStr HKCU "${ARP}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
    WriteRegDWORD HKCU "${ARP}" "NoModify" 1
    WriteRegDWORD HKCU "${ARP}" "NoRepair" 1
    CreateDirectory "$SMPROGRAMS\${APP}"
    CreateShortCut "$SMPROGRAMS\${APP}\${APP}.lnk" "$INSTDIR\${EXE}"
    CreateShortCut "$SMPROGRAMS\${APP}\卸载快捷抽屉.lnk" "$INSTDIR\Uninstall.exe"
    ${If} ${Errors}
        !insertmacro Fail "未能创建完整的安装记录或开始菜单入口，请重新运行安装包。"
    ${EndIf}

    ClearErrors
    ExecWait '"$INSTDIR\${EXE}" --configure-startup' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        !insertmacro Fail "无法配置当前账户的登录自启，请重新运行安装包。"
    ${EndIf}
    ${If} ${Silent}
        Exec '"$INSTDIR\${EXE}" --background'
    ${Else}
        Exec '"$INSTDIR\${EXE}"'
    ${EndIf}
    ${If} ${Errors}
        !insertmacro Fail "已安装快捷抽屉。请从开始菜单打开它。"
    ${EndIf}
SectionEnd

Section "Uninstall"
    SetAutoClose true
    SetOutPath "$TEMP"
    ${If} ${FileExists} "$INSTDIR\${EXE}"
        ClearErrors
        ExecWait '"$INSTDIR\${EXE}" --prepare-uninstall' $0
        ${If} ${Errors}
        ${OrIf} $0 != 0
            !insertmacro Fail "请在抽屉空白处右键选择退出，再重新卸载。"
        ${EndIf}
        ClearErrors
        Delete "$INSTDIR\${EXE}"
        ${If} ${Errors}
            !insertmacro Fail "程序文件正被占用。请关闭使用该文件的程序后重新卸载。"
        ${EndIf}
    ${EndIf}
    ClearErrors
    ReadRegStr $0 HKCU "${RUN}" "QuickDrawer"
    ${If} $0 == '"$INSTDIR\${EXE}" --background'
        DeleteRegValue HKCU "${RUN}" "QuickDrawer"
        DeleteRegValue HKCU "Software\QuickDrawer" "StartupConfigured"
        DeleteRegKey /ifempty HKCU "Software\QuickDrawer"
    ${EndIf}
    Delete "$SMPROGRAMS\${APP}\${APP}.lnk"
    Delete "$SMPROGRAMS\${APP}\卸载快捷抽屉.lnk"
    RMDir "$SMPROGRAMS\${APP}"
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"
    DeleteRegKey HKCU "${ARP}"
SectionEnd
