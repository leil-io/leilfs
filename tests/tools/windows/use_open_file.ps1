# Opens a file twice, to write and to read, prints "ready" and waits for a line on the standard
# input. Then writes, syncs, checks the size, truncates and reads through the handles still open,
# and prints one line with the result of each. Used by check_open_handles in the Windows client tests.
param([string]$Path, [string]$Data, [int]$KeptLength)
$ErrorActionPreference = 'Stop'

function Write-Result([string]$Name, [scriptblock]$Action) {
	try { $result = & $Action } catch { $result = "failed: $($_.Exception.GetBaseException().Message)" }
	[Console]::Out.WriteLine("$Name=$result")
}

# Lets others rename and delete the file, as Linux does. The buffer of 1 byte turns buffering off.
$share = [IO.FileShare]'ReadWrite, Delete'
$writer = New-Object IO.FileStream($Path, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, $share, 1)
$reader = New-Object IO.FileStream($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share, 1)
[Console]::Out.WriteLine('ready')
[void][Console]::In.ReadLine()

$bytes = [Text.Encoding]::ASCII.GetBytes($Data + "`n")
Write-Result 'write' { $writer.Write($bytes, 0, $bytes.Length); 'ok' }
Write-Result 'sync' { $writer.Flush($true); 'ok' }
Write-Result 'size' { $writer.Length }
Write-Result 'truncate' { $writer.SetLength($KeptLength); 'ok' }
Write-Result 'read' {
	$buffer = New-Object byte[] 4096
	[Text.Encoding]::ASCII.GetString($buffer, 0, $reader.Read($buffer, 0, $buffer.Length)).TrimEnd("`n")
}
$writer.Close()
$reader.Close()
