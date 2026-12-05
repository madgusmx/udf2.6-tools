# win-populate.ps1 - Write the reference test tree to a drive and print SHA-256
# of every file ("<hash>  <path>"). Used by win-make-refs.sh and win-check-image.sh.
# Nested directories, empty and large files, names with accents, CJK and emoji
# (UTF-16 surrogate pairs), a 200-character name, 300 small files.
param($L)
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$ErrorActionPreference = "Stop"
$r = "${L}:\"
New-Item -ItemType Directory -Force "$r\docs\nested\deeper\deepest" | Out-Null
New-Item -ItemType Directory -Force "$r\Fotos de año nuevo" | Out-Null
New-Item -ItemType Directory -Force "$r\日本語のフォルダ" | Out-Null
Set-Content -NoNewline -Encoding ascii "$r\hello.txt" "Hello from Windows UDF"
New-Item -ItemType File "$r\empty.bin" | Out-Null
$rng = [System.Random]::new(1234)
foreach ($s in 1, 100, 2047, 2048, 2049, 65536, 1048577, 8388608) {
    $b = New-Object byte[] $s; $rng.NextBytes($b)
    [IO.File]::WriteAllBytes("$r\docs\rand-$s.bin", $b)
}
$z = New-Object byte[] 3145728
[IO.File]::WriteAllBytes("$r\docs\nested\zeros-3M.bin", $z)
Set-Content -Encoding utf8 "$r\Fotos de año nuevo\canción ñandú.txt" "acentos y eñes"
Set-Content -Encoding utf8 "$r\日本語のフォルダ\ファイル.txt" "CJK"
Set-Content -Encoding utf8 "$r\emoji 😀 file.txt" "surrogates"
Set-Content -Encoding utf8 ("$r\docs\nested\deeper\deepest\" + ("L" * 200) + ".txt") "long name"
foreach ($i in 1..300) { Set-Content -Encoding ascii "$r\docs\nested\many-$i.txt" "file $i" }
Get-ChildItem -Recurse -File $r | ForEach-Object {
    $h = (Get-FileHash -Algorithm SHA256 -LiteralPath $_.FullName).Hash.ToLower()
    "$h  $($_.FullName.Substring(3).Replace([char]92, [char]47))"
}
