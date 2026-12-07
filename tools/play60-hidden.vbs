Option Explicit
Dim shell, fso, scriptPath, volume, command
Set shell = CreateObject("WScript.Shell")
Set fso = CreateObject("Scripting.FileSystemObject")

scriptPath = fso.BuildPath(fso.GetParentFolderName(WScript.ScriptFullName), "play60.ps1")
volume = "100"
If WScript.Arguments.Count > 0 Then
    If IsNumeric(WScript.Arguments(0)) Then
        If CLng(WScript.Arguments(0)) >= 0 And CLng(WScript.Arguments(0)) <= 100 Then
            volume = CStr(CLng(WScript.Arguments(0)))
        End If
    End If
End If

command = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File """ & scriptPath & """ -Volume " & volume
shell.Run command, 0, False
