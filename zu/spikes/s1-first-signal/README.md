# Spike S1 — « Premier signal » (P0-1 + P0-2)

**Phase 0 du dossier [docs/zu](../../../docs/zu/README.md).** Ce n'est **pas** du code produit : c'est un prototype jetable qui répond à des questions précises. Le code définitif ira dans `zu/core` (C++20) et `zu/platform/android`.

## 1. Questions posées par ce spike

| # | Question | Critère de réussite (fichier 04, P0-1/P0-2) |
|---|---|---|
| Q1 | Un téléphone Android peut-il capturer en Camera2, encoder en H.264 matériel **sans copie CPU** et émettre en SRT live vers un PC ? | Image reçue et lue par ffplay sur le PC |
| Q2 | Latence glass-to-glass en Wi-Fi local, à 1080p30 | **[À MESURER]** : objectif ≤ 150 ms au p95 en Wi-Fi 5/6 propre (latence SRT 80–120 ms) |
| Q3 | Le double flux (principal 1080p + proxy 360p) depuis **une seule** capture tient-il sans perte d'images ? | 30 i/s sur les deux encodeurs pendant 30 min, sans surchauffe bloquante |
| Q4 | Les horodatages caméra et micro sont-ils sur une base commune (BOOTTIME) ? | Ligne « horodatage BOOTTIME » dans l'écran de statistiques, A/V aligné à l'oreille ± 1 image |
| Q5 | Comportement en cas de coupure Wi-Fi | Reconnexion automatique, image clé immédiate au retour, pas de plantage |

**Aucune de ces valeurs n'a été mesurée à ce jour.** Rien n'a encore tourné sur un vrai téléphone : l'environnement où le code a été écrit n'en a pas.

## 2. Ce qui a été vérifié et ce qui ne l'a pas été

| Élément | Statut |
|---|---|
| Muxer MPEG-TS (`android/tsmux`) | ✅ **Vérifié** : 4 tests JVM. Un H.264 (sans AUD, comme MediaCodec) et un AAC ADTS générés par ffmpeg sont multiplexés, puis relus par `ffprobe` et décodés par `ffmpeg` sans aucune erreur : 120/120 images, 189/189 trames audio. |
| CRC-32/MPEG-2, continuité, regroupement 7 × 188 o | ✅ Vérifié (tests unitaires) |
| Longueur PES vidéo renseignée (≤ 65 535 o) | ✅ Le récepteur sait qu'une image est complète sans attendre la suivante (−1 image de latence, sauf grosses images clés) ; relu par le démultiplexeur C++ du spike S3 |
| Commande de réception ffmpeg/ffplay en listener SRT avec notre `streamid` | ✅ Vérifié en local : émetteur ffmpeg → listener ffmpeg, flux relu en h264 + aac |
| Compilation de l'APK (`assembleDebug`) et lint Android | ✅ Compile, lint sans erreur |
| Pipeline Camera2 → GL → MediaCodec → SRT (srtdroid) **sur appareil** | ❌ **Non testé** : à faire sur tes téléphones |
| Orientation de l'image | ❓ **Inconnue** : selon l'appareil, l'image peut sortir tournée. Corrige-la en direct avec le sélecteur « Rotation » et note la valeur par modèle (c'est une donnée du spike). |
| Latence, débit réel, thermique, autonomie | ❌ Non mesurés |

## 3. Architecture du spike

```
Camera2 (TEMPLATE_RECORD, 30 i/s fixes)
   └─► SurfaceTexture (texture OES, GPU)
         └─► fil GL unique ──► surface d'entrée encodeur PRINCIPAL  (1080p, CBR 10 Mb/s, I toutes les 1 s, sans B-frames)
                          ├──► surface d'entrée encodeur PROXY      (640×360, 0,8 Mb/s)
                          └──► prévisualisation (SurfaceView)
Micro (AudioRecord 48 kHz mono, horodatage BOOTTIME) ──► AAC-LC 128 kb/s (MediaCodec)

PRINCIPAL : TsMuxer(vidéo + audio) ─► TsChunker (1316 o) ─► SrtLink caller ─► PC:7401
PROXY     : TsMuxer(vidéo)         ─► TsChunker          ─► SrtLink caller ─► PC:7403
```

- **Zéro copie CPU de l'image** (invariant I-7) : l'image reste dans le GPU jusqu'à l'encodeur.
- **PTS = horodatage capteur** transmis par `eglPresentationTimeANDROID`. Si le capteur ne fournit pas de base BOOTTIME, on prend l'heure d'arrivée dans le fil GL, et l'écran l'indique.
- **Une liaison SRT = un fil + une file bornée.** En cas de congestion, les messages les plus anciens sont jetés (compteur `drop`). À chaque (re)connexion, une image clé est demandée.
- `streamid` au format SRT Access Control : `#!::r=zu/cam1/main,m=publish`, prêt pour le port unique de la régie (fichier 01).
- **Écarts assumés par rapport au produit** :
  - AAC au lieu d'Opus (A3) ;
  - deux ports (7401/7403) au lieu d'un port unique avec `streamid`, parce que ffplay ne sait pas démultiplexer plusieurs appelants ;
  - pas de canal de contrôle, pas de tally, pas de synchronisation d'horloge avec la régie. C'est le rôle des spikes suivants.

> Le port **7403** est choisi pour ne pas entrer en collision avec la balise de découverte UDP 7402 du dossier de conception.

## 4. Mode d'emploi (Windows)

### 4.1 Installer l'APK

APK de débogage : `android/app/build/outputs/apk/debug/app-debug.apk` (ou fourni directement). Sur le téléphone : activer « Sources inconnues » ou utiliser `adb install -r app-debug.apk`.

### 4.2 Préparer le PC

1. Télécharger une version **complète** de ffmpeg pour Windows qui inclut libsrt (par exemple les builds « full » de gyan.dev). Vérifier avec `ffmpeg -protocols | findstr srt`.
2. Pare-feu Windows : autoriser **UDP 7401 et 7403 en entrée** pour ffplay.exe (réseau privé).
3. Connaître l'IP du PC : `ipconfig` (carte Wi-Fi ou Ethernet du réseau local).

### 4.3 Recevoir

Deux fenêtres PowerShell :

```powershell
# Flux principal (vidéo + audio) — réglages ffplay pour une latence minimale
ffplay -hide_banner -fflags nobuffer -flags low_delay -framedrop -probesize 32768 -analyzeduration 0 -sync ext -window_title "Zu MAIN" "srt://0.0.0.0:7401?mode=listener&latency=120000"

# Flux proxy (vidéo seule)
ffplay -hide_banner -fflags nobuffer -flags low_delay -framedrop -probesize 32768 -analyzeduration 0 -sync ext -window_title "Zu PROXY" "srt://0.0.0.0:7403?mode=listener&latency=120000"
```

⚠️ Dans l'URL ffmpeg, `latency` est en **microsecondes** (120000 = 120 ms). Dans l'application, elle est en millisecondes. SRT retient la plus grande des deux valeurs.

Pour enregistrer le flux brut et l'analyser ensuite :
```powershell
ffmpeg -i "srt://0.0.0.0:7401?mode=listener&latency=120000" -c copy capture.ts
```

### 4.4 Émettre

Dans l'application : saisir l'IP du PC, régler les ports, la latence (120 ms par défaut), le débit et la résolution, puis **DÉMARRER**. L'écran affiche chaque seconde :
- caméra : taille, plage d'i/s, orientation du capteur, base des horodatages ;
- i/s du rendu GL et délai capteur → GL ;
- i/s et débit réel de chaque encodeur, nom du codec matériel, application ou non du mode faible latence ;
- audio : trames produites, base des horodatages ;
- SRT : débit, RTT, pertes, retransmissions, messages jetés, profondeur de file.

## 5. Protocole de mesure (à remplir sur ton matériel)

**Latence glass-to-glass (Q2)**
1. Ouvrir `tools/latency-clock.html` dans un navigateur, en plein écran (F11), sur le moniteur du PC.
2. Filmer ce moniteur avec le téléphone.
3. Placer la fenêtre ffplay « Zu MAIN » à côté de l'horloge, sur le même écran.
4. Photographier l'écran avec un second appareil, en rafale : 10 photos minimum.
5. Pour chaque photo : latence = horloge réelle − horloge visible dans ffplay. Noter la médiane et le pire cas.
6. Répéter avec une latence SRT de 80, 120 et 200 ms, en 1080p puis en 720p.

> Cette mesure inclut le rafraîchissement de l'écran (≈ 16 ms à 60 Hz) et le tampon d'affichage de ffplay. C'est donc une **borne haute** de la latence de Zu, pas sa valeur exacte.

**Tableau de résultats à remplir**

| Téléphone (modèle, Android) | Codec matériel affiché | Wi-Fi (norme, bande, distance) | Résolution / débit | Latence SRT | Latence médiane | Pire cas | i/s main / proxy après 30 min | Pertes SRT | Rotation correcte | Remarques (chauffe, batterie) |
|---|---|---|---|---|---|---|---|---|---|---|
| | | | | | | | | | | |

**Coupure réseau (Q5)** : pendant l'émission, couper puis rétablir le Wi-Fi du PC ou du téléphone. Attendu :
- l'écran passe à « déconnecté » ;
- l'émission reprend seule en quelques secondes après le retour du réseau ;
- l'image revient dès la première image clé.

## 6. Reconstruire

Prérequis : JDK 17 ou plus récent, SDK Android (plateforme 36). Dans `android/` :

```bash
./gradlew :tsmux:test            # tests du muxer (ffmpeg/ffprobe dans le PATH pour le test de bout en bout)
./gradlew :app:assembleDebug     # APK de débogage
```

Sous Windows : `gradlew.bat` avec les mêmes tâches (APK compilé ainsi le 21/12/2026 avec le JDK Temurin 17.0.21 et build-tools 36).

⚠️ **Nom d'utilisateur Windows avec un espace** (par exemple `C:\Users\PC User`) : la compilation échoue avec `java.io.IOException: Unable to establish loopback connection`, causée par `UnixDomainSockets.connect … Invalid argument`. Le JDK ne parvient pas à créer son socket AF_UNIX interne dans un TEMP dont le chemin contient un espace. Contournement : un dossier sans espace pour toutes les JVM.
```powershell
New-Item -ItemType Directory -Force C:\Users\Public\jdktmp
$env:JAVA_TOOL_OPTIONS = "-Djdk.net.unixdomain.tmpdir=C:\Users\Public\jdktmp"
.\gradlew.bat :app:assembleDebug
```

## 7. Dépendances

| Dépendance | Version | Licence | Remarque |
|---|---|---|---|
| srtdroid-core (inclut libsrt) | 1.9.5 | Apache-2.0 (srtdroid), MPL-2.0 (libsrt) **[À VÉRIFIER avant distribution]** | La 1.10.x exige compileSdk 37 |
| Kotlin stdlib | 2.2.21 | Apache-2.0 | |
| androidx.core (transitive via srtdroid) | 1.17.0 | Apache-2.0 | |
| Android Gradle Plugin | 8.13.2 | Apache-2.0 | Build uniquement |

Aucune base de données, aucune autre bibliothèque. Le muxer MPEG-TS est écrit ici (≈ 250 lignes) pour en maîtriser chaque octet : c'est lui qui sera porté dans Zu Core en C++.
