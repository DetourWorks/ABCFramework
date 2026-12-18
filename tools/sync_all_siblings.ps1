[CmdletBinding()]
param(
    [ValidateSet('SYNC', 'CHECK')][string] $Mode = 'SYNC',
    [string] $SiblingRoot = (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)),
    [string[]] $Products
)
$ErrorActionPreference = 'Stop'
$frameworkRoot = Split-Path -Parent $PSScriptRoot
if (-not $PSBoundParameters.ContainsKey('Products')) {
    $Products = $env:ABC_SYNC_SIBLINGS -split ';'
}
$Products = @($Products | ForEach-Object { ([string] $_).Trim() } | Where-Object { $_ })
if ($Products.Count -eq 0) {
    throw 'No products configured. Pass -Products or set ABC_SYNC_SIBLINGS to a semicolon-separated list of sibling directory names.'
}

# Validate every checkout before synchronizing any generated files.
$productRoots = foreach ($product in $Products) {
    $productRoot = Join-Path $SiblingRoot $product
    if (-not (Test-Path -LiteralPath $productRoot -PathType Container)) {
        throw "Product directory does not exist: $productRoot"
    }
    foreach ($identity in @('BrandIdentity.cmake', 'SchemaIdentity.cmake')) {
        $identityPath = Join-Path $productRoot "cmake/$identity"
        if (-not (Test-Path -LiteralPath $identityPath -PathType Leaf)) {
            throw "Product configuration does not exist: $identityPath"
        }
    }
    (Resolve-Path -LiteralPath $productRoot).Path
}

foreach ($productRoot in $productRoots) {
    foreach ($syncScript in @('SyncBrandSdk.cmake', 'SyncBrandSchemas.cmake')) {
        & cmake "-DPRODUCT_ROOT=$productRoot" "-DMODE=$Mode" -P (Join-Path $frameworkRoot "cmake/$syncScript")
        if ($LASTEXITCODE -ne 0) { throw "$productRoot $syncScript $Mode failed ($LASTEXITCODE)" }
    }
}
