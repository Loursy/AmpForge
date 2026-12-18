<#
.SYNOPSIS
    Rasterise the AmpForge mark from docs/logo.svg into the Windows .ico the
    standalone app carries as its taskbar icon.

.DESCRIPTION
    docs/logo.svg is the source of truth for the mark's geometry - the same
    30x30 shapes drawLogoMark() in plugins/04-chain/ChainUI.cpp paints - so
    the taskbar icon is rendered from that file instead of being a hand-drawn
    copy that silently drifts.

    Edge's headless mode does the rasterising: it is present on every Windows
    box that can run the app, and it renders the SVG's gradients, blur filters
    and alpha exactly like the SVG the mark is documented with. Every size is
    rendered from the vector at its final pixel size rather than downscaled
    from one big bitmap, because the fret lines and sparks disappear into mush
    otherwise at 16/24 px.

    The .ico mixes frame formats: 16-64 px are 32bpp DIB frames (the format
    every Windows version and every icon consumer, including .NET's
    System.Drawing.Icon, understands) and 128/256 px are PNG frames (only
    Vista+ needs to read those, and a 256px DIB would bloat the exe by ~250 KB
    for no visible gain).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tools/render-icon.ps1
#>
[CmdletBinding()]
param(
    [string]$OutFile
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $OutFile) { $OutFile = Join-Path $repoRoot 'plugins\04-chain\resources\ampforge.ico' }
$logoPath = Join-Path $repoRoot 'docs\logo.svg'
$sizes = 16, 24, 32, 48, 64, 128, 256
$dibMax = 64   # frames up to this size are DIB, larger ones are PNG

# --- Find a Chromium/Edge binary to render with ---------------------------
$edge = (Get-Command msedge.exe -ErrorAction SilentlyContinue | Select-Object -First 1).Source
if (-not $edge) {
    $edge = @(
        "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
        "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe"
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $edge) { throw 'msedge.exe not found; install Microsoft Edge or put it on PATH.' }

# --- Pull the mark out of docs/logo.svg -----------------------------------
# The file is a 360x96 lockup: <defs> with the gradients, then one
# <g transform="translate(12 12) scale(2.4)"> holding the 30x30 mark, then the
# wordmark. Keep the defs verbatim (they are shared by the mark) and take the
# mark group's children, so the render cannot pick up the lockup's offset.
$svg = Get-Content $logoPath -Raw
$defsStart = $svg.IndexOf('<defs>')
$defsEnd = $svg.IndexOf('</defs>')
if ($defsStart -lt 0 -or $defsEnd -lt 0) { throw "No <defs> block in $logoPath" }
$defs = $svg.Substring($defsStart, $defsEnd + 7 - $defsStart)

$markOpen = '<g transform="translate(12 12) scale(2.4)">'
$markStart = $svg.IndexOf($markOpen)
if ($markStart -lt 0) { throw "No mark group in $logoPath" }
$markStart += $markOpen.Length
$wordmark = $svg.IndexOf('<!-- Two-tone wordmark')
if ($wordmark -lt 0) { throw "No wordmark comment in $logoPath" }
$markInner = $svg.Substring($markStart, $wordmark - $markStart)
$lastClose = $markInner.LastIndexOf('</g>')
if ($lastClose -lt 0) { throw 'Mark group is not closed' }
$markInner = $markInner.Substring(0, $lastClose)

$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ('ampforge-icon-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $tempDir | Out-Null
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)

Add-Type -AssemblyName System.Drawing

try {
    $rendered = @{}
    foreach ($size in $sizes) {
        # Rendering the .svg document directly (no HTML wrapper) keeps the
        # viewport and the SVG's own size identical, so nothing is cropped or
        # offset by the page around it.
        $doc = '<svg xmlns="http://www.w3.org/2000/svg" width="' + $size + '" height="' + $size + '" viewBox="0 0 30 30">' +
               $defs + $markInner + '</svg>'
        $svgFile = Join-Path $tempDir "mark-$size.svg"
        $pngFile = Join-Path $tempDir "mark-$size.png"
        [System.IO.File]::WriteAllText($svgFile, $doc, $utf8NoBom)

        # --default-background-color=00000000 is what keeps the tile's rounded
        # corners transparent instead of flattening them onto white.
        $edgeArgs = @(
            '--headless=new', '--disable-gpu', '--hide-scrollbars', '--no-sandbox',
            '--force-device-scale-factor=1', "--window-size=$size,$size",
            '--default-background-color=00000000', "--screenshot=$pngFile",
            ('file:///' + $svgFile.Replace('\', '/'))
        )
        Start-Process -FilePath $edge -ArgumentList $edgeArgs -Wait -WindowStyle Hidden | Out-Null
        if (-not (Test-Path $pngFile)) { throw "Rendering ${size}px failed" }

        $bitmap = New-Object System.Drawing.Bitmap $pngFile
        $actualWidth = $bitmap.Width
        $actualHeight = $bitmap.Height
        $bitmap.Dispose()
        if ($actualWidth -ne $size -or $actualHeight -ne $size) {
            throw "Rendered ${actualWidth}x${actualHeight} for ${size}px"
        }
        $rendered[$size] = $pngFile
    }

    # --- Assemble the .ico ------------------------------------------------
    Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;

public static class AmpForgeIco
{
    // One 32bpp frame: BITMAPINFOHEADER, bottom-up BGRA pixels, then the 1bpp
    // AND mask (bit set = transparent) that DIB icon frames carry even when
    // the alpha channel already says the same thing.
    static byte[] DibFrame(Bitmap src)
    {
        int w = src.Width, h = src.Height;
        using (var bmp = new Bitmap(w, h, PixelFormat.Format32bppArgb))
        {
            using (var g = Graphics.FromImage(bmp))
            {
                g.CompositingMode = System.Drawing.Drawing2D.CompositingMode.SourceCopy;
                g.DrawImage(src, new Rectangle(0, 0, w, h));
            }
            var ms = new MemoryStream();
            var bw = new BinaryWriter(ms);
            int xorSize = w * h * 4;
            int maskStride = ((w + 31) / 32) * 4;
            int maskSize = maskStride * h;

            bw.Write(40);                 // biSize
            bw.Write(w);                  // biWidth
            bw.Write(h * 2);              // biHeight: XOR bitmap + AND mask
            bw.Write((short)1);           // biPlanes
            bw.Write((short)32);          // biBitCount
            bw.Write(0);                  // biCompression = BI_RGB
            bw.Write(xorSize + maskSize); // biSizeImage
            bw.Write(0); bw.Write(0); bw.Write(0); bw.Write(0);

            var data = bmp.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.ReadOnly,
                                    PixelFormat.Format32bppArgb);
            try
            {
                var row = new byte[w * 4];
                for (int y = h - 1; y >= 0; y--)   // both bitmaps are bottom-up
                {
                    Marshal.Copy(IntPtr.Add(data.Scan0, y * data.Stride), row, 0, w * 4);
                    bw.Write(row);
                }
            }
            finally { bmp.UnlockBits(data); }

            var mask = new byte[maskSize];
            for (int y = 0; y < h; y++)
            {
                int rowStart = (h - 1 - y) * maskStride;
                for (int x = 0; x < w; x++)
                    if (bmp.GetPixel(x, y).A == 0)
                        mask[rowStart + (x / 8)] |= (byte)(0x80 >> (x % 8));
            }
            bw.Write(mask);
            bw.Flush();
            return ms.ToArray();
        }
    }

    public static void Build(string outPath, string[] dibPngs, string[] pngPngs)
    {
        var sizes = new List<int>();
        var frames = new List<byte[]>();
        foreach (var f in dibPngs)
            using (var b = new Bitmap(f)) { sizes.Add(b.Width); frames.Add(DibFrame(b)); }
        foreach (var f in pngPngs)
        {
            using (var b = new Bitmap(f)) { sizes.Add(b.Width); }
            frames.Add(File.ReadAllBytes(f));
        }

        using (var fs = File.Create(outPath))
        using (var bw = new BinaryWriter(fs))
        {
            bw.Write((ushort)0);            // reserved
            bw.Write((ushort)1);            // type: icon
            bw.Write((ushort)sizes.Count);

            // Directory entries are 16 bytes each, so the pixel data starts
            // after the 6-byte header plus one entry per size. Getting this
            // wrong (14) produces an .ico that Explorer silently ignores.
            int offset = 6 + 16 * sizes.Count;
            for (int i = 0; i < sizes.Count; i++)
            {
                int s = sizes[i];
                bw.Write((byte)(s >= 256 ? 0 : s));   // 0 means 256 in an .ico
                bw.Write((byte)(s >= 256 ? 0 : s));
                bw.Write((byte)0);          // palette entries
                bw.Write((byte)0);          // reserved
                bw.Write((ushort)1);        // planes
                bw.Write((ushort)32);       // bits per pixel
                bw.Write((uint)frames[i].Length);
                bw.Write((uint)offset);
                offset += frames[i].Length;
            }
            foreach (var f in frames) bw.Write(f);
        }
    }
}
'@

    $dib = @($sizes | Where-Object { $_ -le $dibMax } | ForEach-Object { $rendered[$_] })
    $png = @($sizes | Where-Object { $_ -gt $dibMax } | ForEach-Object { $rendered[$_] })

    $outDir = Split-Path -Parent $OutFile
    if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Path $outDir | Out-Null }
    [AmpForgeIco]::Build($OutFile, $dib, $png)
    Write-Host ("Wrote {0} ({1:N0} bytes, sizes: {2})" -f $OutFile, (Get-Item $OutFile).Length, ($sizes -join ', '))
}
finally {
    Remove-Item $tempDir -Recurse -Force -ErrorAction SilentlyContinue
}
