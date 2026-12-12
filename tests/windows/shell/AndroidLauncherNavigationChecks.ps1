# Contract test for the Windows WPF Android-inspired launcher shell.
# Does not require Gesher runtime, adb, installed apps or network access.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName PresentationFramework,PresentationCore,WindowsBase

$root = Resolve-Path (Join-Path $PSScriptRoot '../../..')
$xaml = [IO.File]::ReadAllText((Join-Path $root 'tools/package/gesher-panel-dashboard.xaml'), [Text.Encoding]::UTF8)
[xml]$doc = $xaml
$reader = [System.Xml.XmlNodeReader]::new($doc)
try { $window = [System.Windows.Markup.XamlReader]::Load($reader) }
finally { $reader.Close() }

$source = [IO.File]::ReadAllText((Join-Path $root 'tools/package/gesher-control-panel.ps1'), [Text.Encoding]::UTF8)
$tokens = $null
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw 'Source script has syntax errors' }
$wanted = @('Update-AndroidHomeApps','Update-AndroidClock','Set-AndroidCategory','Show-AndroidScreen','Go-AndroidBack')
$definitions = $ast.FindAll({
    param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst]
}, $true)
foreach ($name in $wanted) {
    $fn = @($definitions | Where-Object Name -eq $name | Select-Object -First 1)
    if ($fn.Count -ne 1) { throw "Missing Android function $name" }
    . ([scriptblock]::Create($fn[0].Extent.Text))
}

# The shell navigation tests do not query real host sensors.
function Update-AndroidHostIndicators([switch]$Force) { }
function Get-GesherText([string]$key) {
    if ($key -eq 'android_settings') { return 'Settings' }
    if ($key -eq 'android_apps_count_suffix') { return 'installed apps' }
    return $key
}

$script:ViewState = @{
    AppItems = @(
        [PSCustomObject]@{
            Label='Demo App'; Package='com.example.demo'; IconImage=$null
            LaunchVisibility=[System.Windows.Visibility]::Visible
        },
        [PSCustomObject]@{
            Label='Background Package'; Package='com.example.background'; IconImage=$null
            LaunchVisibility=[System.Windows.Visibility]::Collapsed
        }
    )
}
$isHe = $false
$homeApps = $window.FindName('AndroidHomeApps')
$homeEmpty = $window.FindName('AndroidNoApps')
$homeSearch = $window.FindName('AndroidHomeSearch')
$homeSearchHint = $window.FindName('AndroidHomeSearchHint')
$homeClearSearch = $window.FindName('AndroidHomeClearSearch')
$androidAppsCount = $window.FindName('AndroidAppsCount')
$homePage = $window.FindName('AndroidHomePage')
$settingsPage = $window.FindName('AndroidSettingsPage')
$categoryList = $window.FindName('AndroidSettingsCategories')
$detailHost = $window.FindName('AndroidSettingsDetail')
$appsOverview = $window.FindName('AndroidAppsOverview')
$panelScroll = $window.FindName('PanelScroll')
$pageTitle = $window.FindName('AndroidSettingsPageTitle')
$panelLayout = $window.FindName('PanelLayout')
$appsSplitter = $window.FindName('AppsSplitter')
$upperCardsRow = $window.FindName('UpperCardsRow')
$upperCardsScroll = $window.FindName('UpperCardsScroll')
$script:AndroidRoutes = @(
    @{ Key='apps'; Id='Apps'; Label='android_all_apps' }
)

Update-AndroidHomeApps
$items = @($homeApps.ItemsSource)
if ($items.Count -ne 2 -or $items[0].Package -ne '__gesher_settings__' -or
    $items[1].Package -ne 'com.example.demo') {
    throw 'Home must show Settings as a normal first icon, then launchable apps only.'
}
if ($homeEmpty.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'The Settings app must prevent a false empty-home state.'
}
if ($androidAppsCount.Text -notmatch '^2 installed apps') { throw 'Installed app count is incorrect.' }

$homeSearch.Text = 'demo'
Update-AndroidHomeApps
if ($homeClearSearch.Visibility -ne [System.Windows.Visibility]::Visible) {
    throw 'Search clear action must appear while home search is nonempty.'
}
if (@($homeApps.ItemsSource).Count -ne 1 -or
    @($homeApps.ItemsSource)[0].Package -ne 'com.example.demo') {
    throw 'Home search does not filter Android apps.'
}
$homeSearch.Text = 'settings'
Update-AndroidHomeApps
if (@($homeApps.ItemsSource).Count -ne 1 -or
    @($homeApps.ItemsSource)[0].Package -ne '__gesher_settings__') {
    throw 'Home search cannot find the Settings app.'
}
$homeSearch.Text = ''
Update-AndroidHomeApps
if ($homeClearSearch.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Search clear action must hide when search is empty.'
}

Show-AndroidScreen 'home'
if ($settingsPage.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Settings should not be visible on launcher home.'
}
Show-AndroidScreen 'settings'
if ($categoryList.Visibility -ne [System.Windows.Visibility]::Visible) {
    throw 'The Settings app did not open categories.'
}
Show-AndroidScreen 'apps'
if ($appsOverview.Visibility -ne [System.Windows.Visibility]::Visible -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Settings > Apps must show its own overview, not the installed-apps list.'
}
Show-AndroidScreen 'battery'
if ($window.FindName('AndroidBatteryPage').Visibility -ne [System.Windows.Visibility]::Visible -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Battery settings must use their own child screen.'
}
Show-AndroidScreen 'bluetooth'
if ($window.FindName('AndroidBluetoothPage').Visibility -ne [System.Windows.Visibility]::Visible -or
    $window.FindName('AndroidBatteryPage').Visibility -ne [System.Windows.Visibility]::Collapsed) {
    throw 'Bluetooth settings must have a separate child screen.'
}
Show-AndroidScreen 'apps'
Show-AndroidScreen 'allapps'
if ($appsOverview.Visibility -ne [System.Windows.Visibility]::Collapsed -or
    $panelScroll.Visibility -ne [System.Windows.Visibility]::Visible) {
    throw 'See all apps must open the installed-apps list.'
}
Go-AndroidBack
if ($script:AndroidPage -ne 'apps') { throw 'Back from all apps must open Apps settings.' }
Go-AndroidBack
if ($script:AndroidPage -ne 'settings') { throw 'Back from Apps must open Settings.' }
Go-AndroidBack
if ($script:AndroidPage -ne 'home') { throw 'Back from Settings must return to launcher.' }
$window.Close()
Write-Host 'PASS Android home icon, search, nested Apps and navigation contracts'
