# Génère des flux de test équivalents à ceux de Zu Camera (H.264 sans B-frames, I toutes les 1 s, TS).
# Prérequis : ffmpeg dans le PATH.  Usage : .\tools\make-test-media.ps1  (crée .\media\)
$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path media | Out-Null
$common = @("-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size={0}:rate=30", "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000",
            "-t", "60", "-c:v", "libx264", "-preset", "veryfast", "-profile:v", "high", "-bf", "0", "-g", "30",
            "-b:v", "{1}", "-maxrate", "{1}", "-bufsize", "{2}", "-c:a", "aac", "-b:a", "128k", "-f", "mpegts")
function Make($size, $rate, $buf, $out) {
    $ffArgs = $common | ForEach-Object { $_ -f $size, $rate, $buf }
    & ffmpeg @ffArgs $out
    Write-Host "OK  $out"
}
Make "1920x1080" "10M" "5M" "media\main_1080p30.ts"
Make "640x360"  "800k" "400k" "media\proxy_360p30.ts"
Write-Host "Médias de test prêts dans .\media"
