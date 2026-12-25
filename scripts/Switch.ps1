param([ValidateSet('Enable','Restore')][string]$Mode='Enable',
      [string]$UV4="$env:LOCALAPPDATA\Keil_v5\UV4")
$ErrorActionPreference='Stop'
$target=Join-Path $UV4 'PackInstaller.exe'
$backup=Join-Path $UV4 'PackInstaller.Original.exe'
$hash='E71D17E9D9E6ECCFABB41845EB2A2735B62BF34D148F49A9C7D1600993506119'
$active=(Get-Item -LiteralPath $target).VersionInfo.ProductName -eq 'FastKeil'
if(Get-Process -Name PackInstaller,PackInstaller.Original -ErrorAction SilentlyContinue){throw 'Close Pack Installer first.'}
if($active){
    if((Get-FileHash $backup).Hash -ne $hash){throw 'Original backup mismatch.'}
}elseif((Get-FileHash $target).Hash -ne $hash -or (Test-Path $backup)){throw 'Unknown version or existing backup. No changes made.'}
if($Mode -eq 'Restore'){
    if($active){[IO.File]::Replace($backup,$target,[NullString]::Value)}
    if((Get-FileHash $target).Hash -ne $hash){throw 'Restore failed.'}
    Write-Output 'Original verified.'
    return
}
$stage=Join-Path $UV4 ("FastKeil-"+[guid]::NewGuid()+".exe")
try {
    $out=Join-Path $PSScriptRoot 'artifacts'
    & dotnet publish "$PSScriptRoot\src\FastKeil\FastKeil.csproj" -c Release -r win-x64 --self-contained false -p:PublishSingleFile=true -p:EnableSingleFileAnalyzer=false -o $out
    if($LASTEXITCODE -ne 0){throw 'Build failed.'}
    Copy-Item -LiteralPath (Join-Path $out 'FastKeil.exe') -Destination $stage
    if((Get-Item $stage).VersionInfo.ProductName -ne 'FastKeil'){throw 'Product name mismatch.'}
    if($active){[IO.File]::Replace($stage,$target,[NullString]::Value)}
    else{[IO.File]::Replace($stage,$target,$backup)}
    Write-Output 'FastKeil enabled.'
}finally{if(Test-Path -LiteralPath $stage){Remove-Item -LiteralPath $stage}}
