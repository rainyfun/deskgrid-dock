import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { pathToFileURL } from 'node:url';

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1')), '..');
const svgPath = path.join(repoRoot, 'assets', 'deskgrid.svg');
const outIco = path.join(repoRoot, 'assets', 'deskgrid.ico');
const scratchDir = process.argv[2]
  ? path.resolve(process.argv[2])
  : path.join(repoRoot, 'build', 'icon-build');

const edgeCandidates = [
  'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe',
  'C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe',
];
const edgeExe = edgeCandidates.find((p) => fs.existsSync(p));
if (!edgeExe) {
  throw new Error('Microsoft Edge executable not found.');
}

fs.mkdirSync(scratchDir, { recursive: true });
const svgRaw = fs.readFileSync(svgPath, 'utf8');

const sizes = [256, 128, 64, 48, 32, 16];
const pngBuffers = [];

// Render a single crisp 512x512 master PNG via Edge (above Chromium's min window width)
// with fixed top-left anchoring and transparent background.
const masterSize = 512;
const masterSvg = svgRaw.replace(
  /<svg([^>]*)width="256" height="256"/,
  `<svg$1width="${masterSize}" height="${masterSize}"`
);
const htmlPath = path.join(scratchDir, 'render_icon.html');
const html = `<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8" />
<style>
  html, body {
    margin: 0;
    padding: 0;
    width: ${masterSize}px;
    height: ${masterSize}px;
    overflow: hidden;
    background: transparent !important;
  }
  svg {
    position: fixed;
    left: 0;
    top: 0;
    width: ${masterSize}px;
    height: ${masterSize}px;
    display: block;
  }
</style>
</head>
<body>${masterSvg}</body>
</html>`;
fs.writeFileSync(htmlPath, html, 'utf8');
const htmlUrl = pathToFileURL(htmlPath).href;

const masterPng = path.join(scratchDir, `icon_${masterSize}.png`);
if (fs.existsSync(masterPng)) fs.unlinkSync(masterPng);
execFileSync(edgeExe, [
  '--headless=new',
  '--disable-gpu',
  '--force-device-scale-factor=1',
  '--default-background-color=00000000',
  '--hide-scrollbars',
  `--window-size=${masterSize},${masterSize}`,
  `--screenshot=${masterPng}`,
  htmlUrl,
], { stdio: 'pipe' });
if (!fs.existsSync(masterPng)) {
  throw new Error(`Failed to render ${masterPng}`);
}

// High-quality bicubic downsample using Windows System.Drawing so every size
// (256..16) is razor-sharp, properly centered, and preserves exact alpha.
const psScript = `
Add-Type -AssemblyName System.Drawing
$src = [System.Drawing.Bitmap]::FromFile('${masterPng.replace(/'/g, "''")}')
try {
  foreach ($sz in @(256, 128, 64, 48, 32, 16)) {
    $dst = New-Object System.Drawing.Bitmap($sz, $sz, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($dst)
    try {
      $g.Clear([System.Drawing.Color]::Transparent)
      $g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
      $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
      $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
      $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
      $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
      $attr = New-Object System.Drawing.Imaging.ImageAttributes
      $attr.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)
      $dstRect = New-Object System.Drawing.Rectangle(0, 0, $sz, $sz)
      $g.DrawImage($src, $dstRect, 0, 0, $src.Width, $src.Height, [System.Drawing.GraphicsUnit]::Pixel, $attr)
      $attr.Dispose()
    } finally {
      $g.Dispose()
    }
    $out = Join-Path '${scratchDir.replace(/'/g, "''")}' ("icon_" + $sz + ".png")
    if (Test-Path $out) { Remove-Item $out -Force }
    $dst.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
    $dst.Dispose()
  }
} finally {
  $src.Dispose()
}
`;
execFileSync('powershell.exe', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command', psScript], { stdio: 'pipe' });

for (const size of sizes) {
  const pngPath = path.join(scratchDir, `icon_${size}.png`);
  if (!fs.existsSync(pngPath)) {
    throw new Error(`Failed to generate ${pngPath}`);
  }
  const buf = fs.readFileSync(pngPath);
  // Sanity-check PNG dimensions from IHDR.
  const w = buf.readUInt32BE(16);
  const h = buf.readUInt32BE(20);
  if (w !== size || h !== size) {
    throw new Error(`Size mismatch for ${size}: got ${w}x${h}`);
  }
  pngBuffers.push({ size, buf });
  console.log(`Rendered icon_${size}.png (${w}x${h}, ${buf.length} bytes)`);
}

// Pack Windows Vista+ PNG-in-ICO binary format.
const headerSize = 6;
const entrySize = 16;
let offset = headerSize + entrySize * pngBuffers.length;
const totalSize = offset + pngBuffers.reduce((acc, x) => acc + x.buf.length, 0);
const ico = Buffer.alloc(totalSize);

// ICONDIR
ico.writeUInt16LE(0, 0); // reserved
ico.writeUInt16LE(1, 2); // type = 1 (ICO)
ico.writeUInt16LE(pngBuffers.length, 4); // count

let entryPos = headerSize;
for (const { size, buf } of pngBuffers) {
  // ICONDIRENTRY
  ico.writeUInt8(size >= 256 ? 0 : size, entryPos + 0); // width
  ico.writeUInt8(size >= 256 ? 0 : size, entryPos + 1); // height
  ico.writeUInt8(0, entryPos + 2); // color count
  ico.writeUInt8(0, entryPos + 3); // reserved
  ico.writeUInt16LE(1, entryPos + 4); // color planes
  ico.writeUInt16LE(32, entryPos + 6); // bits per pixel
  ico.writeUInt32LE(buf.length, entryPos + 8); // bytes in res
  ico.writeUInt32LE(offset, entryPos + 12); // image offset

  buf.copy(ico, offset);
  offset += buf.length;
  entryPos += entrySize;
}

fs.writeFileSync(outIco, ico);
console.log(`Wrote ${outIco} (${ico.length} bytes, ${pngBuffers.length} sizes)`);
