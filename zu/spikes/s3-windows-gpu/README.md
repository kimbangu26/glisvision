# Spike S3 — Régie GPU Windows minimale (P0-3)

**Phase 0 du dossier [docs/zu](../../../docs/zu/README.md).** Prototype jetable qui répond à la question la plus risquée de la régie desktop :

> Peut-on, sous Windows, **recevoir** les caméras en SRT, les **décoder** sur le GPU, les **composer**, puis **encoder** la sortie PROGRAM avec l'encodeur matériel (NVENC, Quick Sync, AMF), **sans jamais recopier une image en mémoire CPU** ? Et combien de flux 1080p et 360p un PC donné décode-t-il simultanément ?

## 1. Chaîne testée

```
Zu Camera (Android) ──SRT──► SrtListener :7401/:7403 (un fil par caméra)
fichier .ts (rejoué) ───────► FileSource (×N clones pour le test de capacité)
        │
        ▼  TsDemuxer (C++, portable) → unités d'accès H.264
MfH264Decoder : MFT Microsoft en mode D3D11/DXVA ──► texture NV12 (GPU)
        │
        ▼  Compositor (processeur vidéo D3D11, matériel)
   ├─ MULTIVIEW : mosaïque de toutes les sources (BGRA) ──► fenêtre (copie GPU→GPU)
   └─ PROGRAM  : source choisie (touches 1-9), plein cadre (BGRA)
                       │  conversion BGRA → NV12 (processeur vidéo)
                       ▼
             MfH264Encoder : MFT matérielle asynchrone (NVENC / QSV / AMF)
                       ▼
             TsMuxer (C++) ──► zu_s3_program_<date-heure>.ts
```

**Zéro copie CPU des images (invariant I-7), par construction :**
- aucun `Map()` de texture et aucune surface « staging » dans le code ;
- le décodeur rend des surfaces DXGI, et le programme **s'arrête** plutôt que d'accepter une sortie en mémoire système ;
- seul le flux **compressé** traverse la mémoire CPU (réseau → décodeur, encodeur → fichier).

La confirmation par profilage (GPUView, PIX ou Nsight) fait partie de la mesure à faire (§5).

## 2. Ce qui a été vérifié et ce qui ne l'a pas été

| Élément | Statut |
|---|---|
| Démultiplexeur TS, analyse SPS, muxer TS (C++ portable) | ✅ **Vérifié** sous Linux : 21 contrôles. 1080p ffmpeg → 60/60 images, SPS 1920×1080 (recadrage 1088), blocs aléatoires, perte de paquet détectée et image jetée, remultiplexage validé par ffprobe/ffmpeg |
| Interopérabilité avec le muxer Kotlin de Zu Camera (S1) | ✅ Vérifié : 120 images, 189 trames AAC, SPS 640×360, aucune erreur |
| Compilation de tout le code Windows (D3D11, Media Foundation, Win32) | ✅ Compilé en croisé (Zig/clang, cible x86_64-windows-gnu, `-Wall -Wextra` sans avertissement) et édition de liens réussie, **avec une libsrt factice**. La vraie libsrt est téléchargée par CMake chez toi |
| Exécutable Windows complet avec la **vraie** libsrt 1.5.4 | ✅ Compilé en croisé (Zig/clang 22, x86_64-windows-gnu, liaison statique). Ne dépend que de DLL système Windows 10/11 : d3d11, dxgi, MFPlat, ole32, oleaut32, user32, winmm, ws2_32, UCRT |
| Compilation MSVC (Visual Studio) | ❓ Pas encore faite (facultative : le binaire croisé suffit pour les mesures) |
| Exécution sur un vrai GPU : décodage, composition, encodage | ✅ **Mesuré le 20/12/2026** sur Intel UHD 620 + Quick Sync (Windows 11) : tests OK, 16 sources 1080p30 tenues avec MULTIVIEW et encodage PROGRAM, 0 image jetée. Rapport : [resultats/2026-12-20-uhd620](resultats/2026-12-20-uhd620/rapport-phase0-S3.md) |
| Réception SRT depuis un téléphone | ⏳ Écoute UDP 7401/7403 vérifiée, aucun téléphone encore connecté |
| NVENC, AMF, profilage zéro copie (GPUView/PIX) | ❓ Pas encore fait |

## 3. Construire

### 3.1 Depuis Linux (binaire précompilé, méthode utilisée pour le paquet livré)

```bash
python3 -m venv zigenv && zigenv/bin/pip install ziglang        # Zig 0.17 : clang + en-têtes/libs MinGW
# Chaîne CMake : CMAKE_SYSTEM_NAME=Windows, compilateurs "zig cc/c++ -target x86_64-windows-gnu"
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=windows-zig.cmake \
      -DFETCHCONTENT_SOURCE_DIR_SRT=/chemin/vers/srt-1.5.4      # sources libsrt (si GitHub inaccessible)
cmake --build build-win
```

### 3.2 Sur le PC Windows (Visual Studio)

Prérequis :
1. **Visual Studio 2022 Build Tools**, charge de travail « Développement Desktop en C++ » :
   `winget install Microsoft.VisualStudio.2022.BuildTools --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"`
2. **CMake** : `winget install Kitware.CMake`
3. **ffmpeg** (tests et médias) : `winget install Gyan.FFmpeg`

Dans une « Developer PowerShell for VS 2022 », depuis ce dossier :
```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure     # tests portables
.\build\Release\zu_s3.exe --list                          # GPU + encodeurs matériels détectés
```
CMake télécharge libsrt 1.5.4 depuis GitHub (sans chiffrement pour le spike).

### 3.3 Sur le PC Windows sans Visual Studio (Zig, méthode testée le 21/12/2026)

Environ 100 Mo d'outils au lieu de plusieurs gigaoctets. C'est le même compilateur que le paquet livré (clang 22, x86_64-windows-gnu, liaison statique).
```powershell
winget install zig.zig ; winget install Kitware.CMake ; winget install Ninja-build.Ninja   # puis rouvrir PowerShell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
      "-DCMAKE_TOOLCHAIN_FILE=tools/zig-windows/windows-zig.cmake" "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
cmake --build build
.\build\zu_s3_tests.exe $env:TEMP ; .\build\zu_s3.exe --list
```
`CMAKE_POLICY_VERSION_MINIMUM=3.5` est obligatoire avec CMake 4 : libsrt 1.5.4 déclare une version minimale de CMake inférieure à 3.5. Sous PowerShell, garde les guillemets, sinon `3.5` est coupé en deux arguments.

## 4. Utilisation

```powershell
# Avec les téléphones Zu Camera (S1) : ports 7401 (principal) et 7403 (proxy)
.\build\Release\zu_s3.exe --srt 7401 --srt 7403

# Sans téléphone : médias de test rejoués en temps réel
.\tools\make-test-media.ps1
.\build\Release\zu_s3.exe --file media\main_1080p30.ts --file media\proxy_360p30.ts
```
Dans la fenêtre MULTIVIEW : touches **1 à 9** pour envoyer une source à PROGRAM (sur un clavier AZERTY, ce sont les touches `&`, `é`, `"`… sans Maj), **Échap** pour quitter. La source à l'antenne est **encadrée en rouge** dans la mosaïque.
Le PROGRAM encodé est écrit dans `zu_s3_program_<AAAAMMJJ-HHMMSS>.ts` (ou le fichier donné par `--out`), pour qu'une session n'écrase jamais la précédente. L'encodage ne démarre qu'à la **première image reçue** : une régie SRT sans téléphone ne crée aucun fichier. Contrôle avec `ffprobe`.

Statistiques chaque seconde (console + `zu_s3_stats_<AAAAMMJJ-HHMMSS>.csv`, ou `--csv`). La console est vidée chaque seconde, donc un journal redirigé (`> log.txt`) se lit en direct :
- par source : taille, i/s décodées, débit reçu, temps d'appel du décodeur, pertes TS, et RTT/pertes SRT ;
- composition : temps GPU mesuré par requêtes d'horodatage ;
- encodeur : i/s, latence soumission → sortie, images jetées. Une image « jetée » est refusée parce que la file de l'encodeur est pleine (2 images) : elle n'est pas comptée dans « images entrées ».

## 5. Protocole de mesure (porte P0-3)

| # | Mesure | Commande | Résultat attendu |
|---|---|---|---|
| M1 | Encodeurs disponibles | `zu_s3 --list` | Nom exact (NVIDIA / Intel QSV / AMD) |
| M2 | Capacité de décodage 1080p30 | `zu_s3 --file media\main_1080p30.ts --clones N --headless --no-encode --duration 60`, avec N = 4, 8, 12, 16… | Plus grand N tenant 30 i/s sur **toutes** les sources pendant 60 s |
| M3 | Capacité de décodage 360p30 | idem avec `proxy_360p30.ts` | Plus grand N à 30 i/s |
| M4 | Chaîne complète | `zu_s3 --file media\main_1080p30.ts --clones 4 --file media\proxy_360p30.ts --clones 4 --duration 120` | Encodeur à 30 i/s, 0 image jetée ; temps de composition GPU noté |
| M5 | Chaque encodeur matériel | M4 avec `--encoder 0`, puis `1`, etc. | Latence d'encodage et i/s pour chacun |
| M6 | Absence de copie CPU | M4 sous **GPUView** ou **PIX** (capture de timing) | Aucun transfert GPU → CPU de surface vidéo |
| M7 | Caméras réelles | `zu_s3 --srt 7401 --srt 7403` avec 1 à 4 téléphones S1 | i/s, pertes SRT, stabilité sur 30 min |

Envoie-moi le fichier `zu_s3_stats.csv` de chaque mesure avec la sortie de `--list` : j'en ferai le rapport de Phase 0 et l'ADR (décision d'architecture) correspondante.

## 6. Limites assumées du spike

- **Pas d'audio** : il sera traité au spike WASAPI. Le flux audio des caméras est ignoré à la réception.
- **Couleurs** : conversion BT.709 « studio » en dur. La lecture des métadonnées VUI viendra dans Zu Core.
- **Anneau de 8 surfaces NV12** : la réutilisation d'une surface suppose que l'encodeur en garde moins de 8 en vol. C'est vrai en mode faible latence, mais à surveiller (le compteur d'images jetées l'indiquerait).
- **Vues d'entrée du processeur vidéo recréées à chaque image** : le coût est faible, mais il sera mis en cache dans Zu Core.
- **Une seule horloge** : le compositeur tourne à 30 i/s fixes et prend la dernière image de chaque source, sans synchronisation par horodatage. C'est le rôle de P0-5 et de la Phase 1.
- Pas de chiffrement SRT (libsrt compilée sans OpenSSL).
