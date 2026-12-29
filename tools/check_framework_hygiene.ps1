[CmdletBinding()]
param(
    [string]$RepoRoot = (Split-Path -Parent $PSScriptRoot)
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $RepoRoot).Path
$failures = [System.Collections.Generic.List[string]]::new()

# 1. No raw thread_local in core/ or engines/ (manual-map Core requires FLS via thread_local_value.hpp)
$cppFiles = Get-ChildItem -Path (Join-Path $root 'core'), (Join-Path $root 'engines') `
    -Recurse -File -Include *.c, *.cc, *.cpp, *.h, *.hpp
foreach ($f in $cppFiles) {
    $lines = Get-Content -LiteralPath $f.FullName
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        if ($line -match '^\s*(//|\*)') { continue }
        $code = ($line -split '//', 2)[0]
        if ($code -match '\bthread_local\b') {
            $rel = [IO.Path]::GetRelativePath($root, $f.FullName)
            $failures.Add("Forbidden raw thread_local in ${rel}:$($i + 1) (use abc/thread_local_value.hpp)")
        }
    }
}

# 2. Verify ManagedSdk.cmake lists every *.in template under sdk/templates/ and vice versa
$managedPath = Join-Path $root 'sdk/templates/ManagedSdk.cmake'
if (!(Test-Path -LiteralPath $managedPath)) {
    $failures.Add('Missing sdk/templates/ManagedSdk.cmake')
} else {
    $managedText = Get-Content -LiteralPath $managedPath -Raw
    $listed = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($m in [regex]::Matches($managedText, '([A-Za-z0-9_./-]+\.in)')) {
        [void]$listed.Add(($m.Groups[1].Value -replace '\\', '/'))
    }
    $diskTemplates = Get-ChildItem -Path (Join-Path $root 'sdk/templates') -Recurse -File -Filter *.in |
        ForEach-Object { ([IO.Path]::GetRelativePath((Join-Path $root 'sdk/templates'), $_.FullName) -replace '\\', '/') }
    $onDisk = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($t in $diskTemplates) { [void]$onDisk.Add($t) }

    foreach ($t in $listed) {
        if (!$onDisk.Contains($t)) {
            $failures.Add("sdk/templates/ManagedSdk.cmake references missing template: $t")
        }
    }
    foreach ($t in $onDisk) {
        if (!$listed.Contains($t)) {
            $failures.Add("Unregistered SDK template under sdk/templates/: $t")
        }
    }
}

# 3. Validate all JSON Schema templates under schemas/templates/*.in parse as JSON after placeholder substitution
$schemaTemplates = Get-ChildItem -Path (Join-Path $root 'schemas/templates') -Recurse -File -Filter '*.json.in'
foreach ($st in $schemaTemplates) {
    $raw = Get-Content -LiteralPath $st.FullName -Raw
    # Line-leading placeholders expand to optional property lines; array/scalar/string placeholders get valid JSON tokens.
    $rendered = [regex]::Replace($raw, '(?m)^[ \t]*@[A-Z0-9_]+@[ \t]*\r?$', '')
    $rendered = [regex]::Replace($rendered, '(?m)^@[A-Z0-9_]+@', '')
    $rendered = [regex]::Replace($rendered, '\}@[A-Z0-9_]+@', '}')
    $rendered = [regex]::Replace($rendered, '\[@[A-Z0-9_]+@\]', '["placeholder"]')
    $rendered = [regex]::Replace($rendered, ':\s*@[A-Z0-9_]+@', ': 1')
    $rendered = [regex]::Replace($rendered, '@[A-Z0-9_]+@', 'placeholder')
    try {
        $null = $rendered | ConvertFrom-Json -ErrorAction Stop
    } catch {
        $rel = [IO.Path]::GetRelativePath($root, $st.FullName)
        $failures.Add("Invalid JSON syntax in schema template ${rel}: $($_.Exception.Message)")
    }
}

# 4. Verify git diff --check when inside a Git repository
if (Test-Path -LiteralPath (Join-Path $root '.git')) {
    & git -C $root diff --check | Out-Null
    if ($LASTEXITCODE -ne 0) {
        $failures.Add('git diff --check reported whitespace or conflict marker errors')
    }
}

if ($failures.Count -gt 0) {
    foreach ($err in $failures) {
        Write-Error $err -ErrorAction Continue
    }
    exit 1
}

Write-Output "ABCFramework hygiene checks passed ($($cppFiles.Count) source files, $($schemaTemplates.Count) schema templates)."
