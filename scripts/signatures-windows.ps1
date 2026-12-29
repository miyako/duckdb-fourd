# Signs an extension before and after DuckDB's footer is appended, and says what Windows and DuckDB think of it.
#
#   scripts/signatures-windows.ps1 fourd.duckdb_extension
#
# For a throw-away machine: it trusts a certificate made on the spot. Nothing is published.
param([Parameter(Mandatory)][string]$Extension)
$ErrorActionPreference = 'Stop'
$work = Join-Path ([IO.Path]::GetTempPath()) ([Guid]::NewGuid())
$bytes = [IO.File]::ReadAllBytes((Resolve-Path $Extension))
# DuckDB's footer: a WebAssembly section header, 256 bytes of metadata and 256 bytes for DuckDB's signature
$footer = 534
$bare = $bytes[0..($bytes.Length - $footer - 1)]
$tail = $bytes[($bytes.Length - $footer)..($bytes.Length - 1)]

$certificate = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=fourd-duckdb test' `
    -CertStoreLocation Cert:\LocalMachine\My
foreach ($name in 'Root', 'TrustedPublisher') {
    $store = [Security.Cryptography.X509Certificates.X509Store]::new($name, 'LocalMachine')
    $store.Open('ReadWrite'); $store.Add($certificate); $store.Close()
}
function Sign($path) {
    # Authenticode goes by the file name
    $dll = "$path.dll"
    Move-Item $path $dll
    Set-AuthenticodeSignature $dll $certificate -HashAlgorithm SHA256 | Out-Null
    Move-Item $dll $path
}
function Report($what, $path) {
    Copy-Item $path "$path.dll"
    $status = (Get-AuthenticodeSignature "$path.dll").Status
    python -c "import duckdb, sys; duckdb.connect(config={'allow_unsigned_extensions': True}).load_extension(sys.argv[1])" $path 2>$null
    $loads = if ($LASTEXITCODE -eq 0) { 'loads' } else { 'does NOT load' }
    "${what}: signature $status, $loads"
}
function NewFile($folder, $content) {
    $path = Join-Path (New-Item -ItemType Directory (Join-Path $work $folder)) 'fourd.duckdb_extension'
    [IO.File]::WriteAllBytes($path, [byte[]]$content)
    $path
}
$path = NewFile 'bare' $bare
Sign $path
Report 'signed, no footer' $path
$before = NewFile 'before' ([IO.File]::ReadAllBytes($path) + $tail)
Report 'signed, then footer' $before
$after = NewFile 'after' $bytes
Sign $after
Report 'footer, then signed' $after
exit 0
