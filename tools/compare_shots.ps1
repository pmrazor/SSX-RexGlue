<#
.SYNOPSIS
  Compares two directories of automation screenshots (cp_<name>.png checkpoints
  and shot_NNNNs.png periodic shots): a reference run (xenos GPU emulation)
  against a test run (e.g. --ssx_renderer=native).

.DESCRIPTION
  Checkpoint files cp_<name>.png are paired first by exact file name. The
  remaining shot_NNNNs.png files are paired by nearest timestamp (within
  -MaxSkew seconds). Per pair it computes mean SSIM on luma (8x8 windows,
  C1=(0.01*255)^2, C2=(0.03*255)^2, at -Scale size), mean absolute difference
  per RGB channel, and an R/B-swap hint (test with R and B swapped scores
  clearly higher than unswapped). Writes diff_<pair>.png (abs luma diff x4) and
  sbs_<pair>.png (reference | test | heatmap) plus report.csv to -Out; the table
  and CSV list checkpoint pairs first (Kind = checkpoint), then time pairs
  (Kind = time). The FPS overlay box (-IgnoreRect, source pixels of the
  reference resolution) is excluded from SSIM windows and the mean difference.
  Pass -IgnoreRect "" to disable. Exit code 0 if every pair passes
  (SSIM >= -Threshold), 1 otherwise (also when no pairs are found). Needs only
  Windows PowerShell 5.1 (System.Drawing + Add-Type).

.EXAMPLE
  .\tools\compare_shots.ps1 -Reference C:\tmp\run_xen -Test C:\tmp\run_native
.EXAMPLE
  .\tools\compare_shots.ps1 -Reference C:\tmp\run_xen -Test C:\tmp\run_native -Out C:\tmp\cmp -Threshold 0.85 -MaxSkew 2
.EXAMPLE
  .\tools\compare_shots.ps1 -Reference a -Test b -IgnoreRect ""   # compare the whole frame
#>
param(
    [Parameter(Mandatory = $true)][string]$Reference,
    [Parameter(Mandatory = $true)][string]$Test,
    [string]$Out,
    [int]$MaxSkew = 3,
    [double]$Threshold = 0.90,
    [double]$Scale = 0.25,
    [string]$IgnoreRect = "0,0,300,90"
)
$ErrorActionPreference = 'Stop'
if (-not $Out) { $Out = Join-Path $Test 'compare' }
New-Item -ItemType Directory -Force -Path $Out | Out-Null

Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;

public class ShotImg {
    public int W, H; public byte[] Bgra;   // top-down BGRA
    public static ShotImg Load(string path) {
        using (Bitmap src = new Bitmap(path)) {
            ShotImg r = new ShotImg(); r.W = src.Width; r.H = src.Height;
            BitmapData d = src.LockBits(new Rectangle(0, 0, r.W, r.H), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
            r.Bgra = new byte[r.W * r.H * 4];
            for (int y = 0; y < r.H; y++)
                Marshal.Copy(new IntPtr(d.Scan0.ToInt64() + (long)y * d.Stride), r.Bgra, y * r.W * 4, r.W * 4);
            src.UnlockBits(d);
            return r;
        }
    }
    // Area-average resample to nw x nh.
    public ShotImg Resize(int nw, int nh) {
        ShotImg o = new ShotImg(); o.W = nw; o.H = nh; o.Bgra = new byte[nw * nh * 4];
        for (int y = 0; y < nh; y++) {
            int y0 = (int)((long)y * H / nh), y1 = Math.Max(y0 + 1, (int)((long)(y + 1) * H / nh));
            for (int x = 0; x < nw; x++) {
                int x0 = (int)((long)x * W / nw), x1 = Math.Max(x0 + 1, (int)((long)(x + 1) * W / nw));
                long b = 0, g = 0, r = 0; int n = 0;
                for (int yy = y0; yy < y1; yy++) {
                    int i = (yy * W + x0) * 4;
                    for (int xx = x0; xx < x1; xx++, i += 4) { b += Bgra[i]; g += Bgra[i + 1]; r += Bgra[i + 2]; n++; }
                }
                int k = (y * nw + x) * 4;
                o.Bgra[k] = (byte)(b / n); o.Bgra[k + 1] = (byte)(g / n); o.Bgra[k + 2] = (byte)(r / n); o.Bgra[k + 3] = 255;
            }
        }
        return o;
    }
    public void Save(string path) {
        using (Bitmap bmp = new Bitmap(W, H, PixelFormat.Format32bppArgb)) {
            BitmapData d = bmp.LockBits(new Rectangle(0, 0, W, H), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
            for (int y = 0; y < H; y++)
                Marshal.Copy(Bgra, y * W * 4, new IntPtr(d.Scan0.ToInt64() + (long)y * d.Stride), W * 4);
            bmp.UnlockBits(d);
            bmp.Save(path, ImageFormat.Png);
        }
    }
}

public static class ShotCmp {
    static float[] Luma(ShotImg a, bool swapRB) {
        float[] l = new float[a.W * a.H];
        for (int i = 0; i < l.Length; i++) {
            float b = a.Bgra[i * 4], g = a.Bgra[i * 4 + 1], r = a.Bgra[i * 4 + 2];
            if (swapRB) { float t = r; r = b; b = t; }
            l[i] = 0.299f * r + 0.587f * g + 0.114f * b;
        }
        return l;
    }
    // Mean SSIM over 8x8 windows (stride 4). Windows touching the ignore rect are skipped.
    static double Ssim(float[] a, float[] b, int w, int h, int rx0, int ry0, int rx1, int ry1) {
        const double C1 = (0.01 * 255) * (0.01 * 255), C2 = (0.03 * 255) * (0.03 * 255);
        double sum = 0; long cnt = 0;
        for (int y = 0; y + 8 <= h; y += 4)
            for (int x = 0; x + 8 <= w; x += 4) {
                if (x < rx1 && x + 8 > rx0 && y < ry1 && y + 8 > ry0) continue;
                double ma = 0, mb = 0, saa = 0, sbb = 0, sab = 0;
                for (int j = 0; j < 8; j++) {
                    int i = (y + j) * w + x;
                    for (int k = 0; k < 8; k++) {
                        double p = a[i + k], q = b[i + k];
                        ma += p; mb += q; saa += p * p; sbb += q * q; sab += p * q;
                    }
                }
                ma /= 64; mb /= 64;
                double va = saa / 64 - ma * ma, vb = sbb / 64 - mb * mb, cov = sab / 64 - ma * mb;
                sum += ((2 * ma * mb + C1) * (2 * cov + C2)) / ((ma * ma + mb * mb + C1) * (va + vb + C2));
                cnt++;
            }
        return cnt > 0 ? sum / cnt : 1.0;
    }
    static void ScaleRect(int[] rc, int srcW, int srcH, int w, int h, out int x0, out int y0, out int x1, out int y1) {
        if (rc == null) { x0 = y0 = x1 = y1 = 0; return; }
        x0 = (int)Math.Floor(rc[0] * (double)w / srcW); y0 = (int)Math.Floor(rc[1] * (double)h / srcH);
        x1 = (int)Math.Ceiling(rc[2] * (double)w / srcW); y1 = (int)Math.Ceiling(rc[3] * (double)h / srcH);
    }
    // rc = x0,y0,x1,y1 in reference source pixels (or null). Returns {ssim, madR, madG, madB, ssimSwapped}.
    public static double[] Compare(ShotImg refFull, ShotImg tstFull, double scale, int[] rc, int viewW, int viewH, string diffPath, string sbsPath) {
        int w = Math.Max(8, (int)(refFull.W * scale)), h = Math.Max(8, (int)(refFull.H * scale));
        ShotImg a = refFull.Resize(w, h), b = tstFull.Resize(w, h);
        int rx0, ry0, rx1, ry1; ScaleRect(rc, refFull.W, refFull.H, w, h, out rx0, out ry0, out rx1, out ry1);
        float[] la = Luma(a, false);
        double ssim = Ssim(la, Luma(b, false), w, h, rx0, ry0, rx1, ry1);
        double ssimSw = Ssim(la, Luma(b, true), w, h, rx0, ry0, rx1, ry1);

        ShotImg va = refFull.Resize(viewW, viewH), vb = tstFull.Resize(viewW, viewH);
        int vx0, vy0, vx1, vy1; ScaleRect(rc, refFull.W, refFull.H, viewW, viewH, out vx0, out vy0, out vx1, out vy1);
        double[] mad = new double[3]; long n = 0;
        ShotImg heat = new ShotImg(); heat.W = viewW; heat.H = viewH; heat.Bgra = new byte[viewW * viewH * 4];
        for (int y = 0; y < viewH; y++)
            for (int x = 0; x < viewW; x++) {
                int i = (y * viewW + x) * 4;
                bool ign = x >= vx0 && x < vx1 && y >= vy0 && y < vy1;
                int db = Math.Abs(va.Bgra[i] - vb.Bgra[i]), dg = Math.Abs(va.Bgra[i + 1] - vb.Bgra[i + 1]), dr = Math.Abs(va.Bgra[i + 2] - vb.Bgra[i + 2]);
                int dl = ign ? 0 : (int)Math.Min(255, 4 * (0.299 * dr + 0.587 * dg + 0.114 * db));
                heat.Bgra[i] = heat.Bgra[i + 1] = heat.Bgra[i + 2] = (byte)dl; heat.Bgra[i + 3] = 255;
                if (!ign) { mad[0] += dr; mad[1] += dg; mad[2] += db; n++; }
            }
        heat.Save(diffPath);
        ShotImg sbs = new ShotImg(); sbs.W = viewW * 3 + 8; sbs.H = viewH; sbs.Bgra = new byte[sbs.W * sbs.H * 4];
        for (int i = 3; i < sbs.Bgra.Length; i += 4) sbs.Bgra[i] = 255;
        ShotImg[] parts = { va, vb, heat };
        for (int p = 0; p < 3; p++)
            for (int y = 0; y < viewH; y++)
                Buffer.BlockCopy(parts[p].Bgra, y * viewW * 4, sbs.Bgra, (y * sbs.W + p * (viewW + 4)) * 4, viewW * 4);
        sbs.Save(sbsPath);
        if (n == 0) n = 1;
        return new double[] { ssim, mad[0] / n, mad[1] / n, mad[2] / n, ssimSw };
    }
}
'@

function Get-Shots([string]$dir) {
    Get-ChildItem -LiteralPath $dir -Filter 'shot_*s.png' | ForEach-Object {
        if ($_.Name -match '^shot_(\d+)s\.png$') { [pscustomobject]@{ T = [int]$Matches[1]; Path = $_.FullName; Name = $_.Name } }
    } | Sort-Object T
}

function Get-Checkpoints([string]$dir) {
    Get-ChildItem -LiteralPath $dir -Filter 'cp_*.png' | ForEach-Object {
        if ($_.Name -match '^cp_(.+)\.png$') { [pscustomobject]@{ Path = $_.FullName; Name = $_.Name } }
    } | Sort-Object Name
}

$rc = $null
if ($IgnoreRect -and $IgnoreRect.Trim()) {
    $rc = [int[]]($IgnoreRect -split '\s*,\s*')
    if ($rc.Count -ne 4) { throw "-IgnoreRect must be 'x0,y0,x1,y1'" }
}

$refs = @(Get-Shots $Reference)
$tsts = @(Get-Shots $Test)
$cpRefs = @(Get-Checkpoints $Reference)
$cpTsts = @(Get-Checkpoints $Test)

# Compare jobs in report order: checkpoints first (exact cp_<name>.png name
# match), then periodic shots paired by nearest timestamp.
$jobs = @()
$usedCpR = @{}; $usedCpT = @{}
$cpTstByName = @{}
foreach ($t in $cpTsts) { $cpTstByName[$t.Name] = $t }
foreach ($r in $cpRefs) {
    if (-not $cpTstByName.ContainsKey($r.Name)) { continue }
    $t = $cpTstByName[$r.Name]
    $usedCpR[$r.Name] = 1; $usedCpT[$t.Name] = 1
    $jobs += [pscustomobject]@{ Kind = 'checkpoint'; Ref = $r; Test = $t; Base = [IO.Path]::GetFileNameWithoutExtension($r.Name) }
}

# Greedy pairing by smallest time difference within MaxSkew; each file used once.
$cands = foreach ($r in $refs) { foreach ($t in $tsts) {
    $d = [Math]::Abs($r.T - $t.T); if ($d -le $MaxSkew) { [pscustomobject]@{ D = $d; R = $r; T = $t } } } }
$usedR = @{}; $usedT = @{}; $pairs = @()
foreach ($c in ($cands | Sort-Object D, @{Expression = { $_.R.T } })) {
    if ($usedR.ContainsKey($c.R.Name) -or $usedT.ContainsKey($c.T.Name)) { continue }
    $usedR[$c.R.Name] = 1; $usedT[$c.T.Name] = 1; $pairs += $c
}
$pairs = @($pairs | Sort-Object { $_.R.T })
foreach ($p in $pairs) {
    $base = ('{0:D4}s_{1:D4}s' -f $p.R.T, $p.T.T)
    $jobs += [pscustomobject]@{ Kind = 'time'; Ref = $p.R; Test = $p.T; Base = $base }
}

$unCpR = @($cpRefs | Where-Object { -not $usedCpR.ContainsKey($_.Name) })
$unCpT = @($cpTsts | Where-Object { -not $usedCpT.ContainsKey($_.Name) })
$unR = @($refs | Where-Object { -not $usedR.ContainsKey($_.Name) })
$unT = @($tsts | Where-Object { -not $usedT.ContainsKey($_.Name) })

$rows = @()
foreach ($j in $jobs) {
    $a = [ShotImg]::Load($j.Ref.Path); $b = [ShotImg]::Load($j.Test.Path)
    $vw = [Math]::Min(960, $a.W); $vh = [int]($a.H * $vw / $a.W)
    $m = [ShotCmp]::Compare($a, $b, $Scale, $rc, $vw, $vh, (Join-Path $Out "diff_$($j.Base).png"), (Join-Path $Out "sbs_$($j.Base).png"))
    $hint = if ($m[4] -gt $m[0] + 0.05) { 'RB-SWAP?' } else { '-' }
    $rows += [pscustomobject]@{
        Kind = $j.Kind
        Pair = "$($j.Ref.Name) | $($j.Test.Name)"; SSIM = [Math]::Round($m[0], 4)
        MadR = [Math]::Round($m[1], 2); MadG = [Math]::Round($m[2], 2); MadB = [Math]::Round($m[3], 2)
        SSIM_RBSwapped = [Math]::Round($m[4], 4); RBSwapHint = $hint
        Result = if ($m[0] -ge $Threshold) { 'PASS' } else { 'FAIL' }
    }
}
$rows | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
$rows | Export-Csv -Path (Join-Path $Out 'report.csv') -NoTypeInformation -Encoding UTF8
if ($unCpR.Count) { Write-Host ("Unpaired reference checkpoint: " + (($unCpR | ForEach-Object Name) -join ', ')) }
if ($unCpT.Count) { Write-Host ("Unpaired test checkpoint: " + (($unCpT | ForEach-Object Name) -join ', ')) }
if ($unR.Count) { Write-Host ("Unpaired reference: " + (($unR | ForEach-Object Name) -join ', ')) }
if ($unT.Count) { Write-Host ("Unpaired test: " + (($unT | ForEach-Object Name) -join ', ')) }
Write-Host "Output: $Out"
if ($rows.Count -eq 0) { Write-Host 'No pairs found.'; exit 1 }
if (@($rows | Where-Object Result -eq 'FAIL').Count -gt 0) { exit 1 }
exit 0
