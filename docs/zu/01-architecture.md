# 01 — Architecture, technologies, transport, synchronisation, GPU, performances, moteurs

Couvre les points 1 à 8 du cahier des charges.

---

## 1. Architecture générale

### 1.1 Vue en couches

```
┌───────────────────────────────────────────────────────────────────────────┐
│  COUCHE INTERFACE (Flutter — Android & Windows)                           │
│  Accueil · Camera UI · Régie Simple · Régie Pro · Monitor · Remote        │
│  → affiche des textures GPU, envoie des commandes, reçoit des deltas d'état│
├───────────────────────────── Pont FFI (dart:ffi) ─────────────────────────┤
│  ZU CORE (C++20, bibliothèque partagée libzucore)                         │
│                                                                           │
│  ┌─ Plan de contrôle ──────────────────────────────────────────────────┐  │
│  │ Production State Store · Command Bus · Event Bus · Project Engine   │  │
│  │ Remote Control Engine · Security Engine · Monitoring Engine         │  │
│  └─────────────────────────────────────────────────────────────────────┘  │
│  ┌─ Plan média (temps réel) ───────────────────────────────────────────┐  │
│  │ Network Discovery · Video/Audio Transport · Synchronization (Clock) │  │
│  │ Video Decoder · GPU Compositor · Scene · Graphics · Transition      │  │
│  │ Audio Mixer · Encoder · Recording · Streaming/Multistream · Intercom│  │
│  │ Replay · Media Player · Camera Engine (mode Camera)                 │  │
│  └─────────────────────────────────────────────────────────────────────┘  │
├───────────────────── Interfaces de plateforme (HAL Zu) ───────────────────┤
│  IVideoDecoder · IVideoEncoder · IGpuDevice · IAudioDevice · ICamera      │
│  IScreenCapture · ISecureVault · INetworkInfo · IThermal · IDisplayOut    │
├──────────────────────────────┬────────────────────────────────────────────┤
│  Backend ANDROID             │  Backend WINDOWS                           │
│  Camera2 (Kotlin+NDK)        │  Media Foundation / D3D11 Video            │
│  AMediaCodec (NDK)           │  MF H.264/HEVC MFT, NVENC/QSV/AMF (option) │
│  EGL + OpenGL ES 3.1         │  Direct3D 11                               │
│  Oboe (AAudio)               │  WASAPI (ASIO en option)                   │
│  NSD (mDNS), Keystore        │  DnsServiceRegister (mDNS), DPAPI          │
│  MediaProjection, Presentation│ Windows.Graphics.Capture, fenêtre D3D sortie│
└──────────────────────────────┴────────────────────────────────────────────┘
```

### 1.2 Principes

- **Plan de contrôle et plan média séparés.** Le plan de contrôle (état, commandes, droits) est transactionnel et lent (millisecondes). Le plan média est temps réel, sans verrou bloquant sur les chemins critiques, et sans allocation dans le fil audio.
- **Source unique de vérité.** La régie détient l'`ProductionState`. Tous les clients (interface locale, télécommandes, moniteurs) s'y abonnent et reçoivent des **deltas révisionnés**. L'interface locale n'a aucun privilège particulier : c'est un client parmi d'autres, avec un rôle de propriétaire.
- **Graphe média explicite.** Sources → (décodage) → textures/tampons audio horodatés → compositeur/mixeur → bus PROGRAM / CLEAN / PREVIEW / MULTIVIEW / ISO → encodeurs → puits (fichiers, destinations, moniteurs).
- **Dégradation contrôlée.** Un « Budget Manager » (§7) décide de ce qui est décodé, à quelle qualité et à quelle cadence, selon les capacités mesurées.

### 1.3 Les rôles d'un appareil

Le même binaire contient les quatre modes. Le mode actif charge uniquement les moteurs nécessaires.

| Mode | Moteurs actifs |
|---|---|
| CAMERA | Camera Engine, Encoder (×1–3), Transport (émission), Clock (esclave), Control client, Intercom (réception + PTT), Monitoring (local) |
| STUDIO | Tous les moteurs de la régie |
| MONITOR | Control client, Transport (réception d'un flux de supervision), Decoder, rendu simple, compteurs audio |
| REMOTE | Control client uniquement, plus des vignettes basse définition optionnelles |

---

## 2. Technologies retenues

### 2.1 Tableau des choix

| Domaine | Choix proposé | Alternatives écartées | Justification |
|---|---|---|---|
| Langage du cœur | **C++20** | Rust, Kotlin/JVM, C# | Toutes les API critiques (AMediaCodec, D3D11, Media Foundation, libsrt, FFmpeg, Oboe) sont en C/C++. Rust ajouterait une couche d'interfaçage partout sur le chemin critique. Rust reste envisageable pour des services isolés, comme le relais. |
| Construction | CMake + vcpkg ; Gradle/AGP pour Android ; MSVC 2022 | Bazel | Standard, bien supporté par l'Android NDK et MSVC. |
| Interface | **Flutter** (Impeller), textures externes | Qt 6 Quick, Compose Multiplatform, Electron, WinUI + Compose | Un seul code d'interface pour Android et Windows, rendu GPU, très bon tactile, licence BSD. Compose Desktop repose sur la JVM et convient mal ici. Electron est exclu pour un outil temps réel. **Le risque** est l'interopérabilité des textures sur Windows (partage D3D11) : il est validé en Phase 0 (P0-4), avec Qt Quick en repli. |
| Caméra Android | Camera2 (Kotlin) + rendu GL en NDK | CameraX | CameraX simplifie l'usage courant mais masque les contrôles manuels (ISO, vitesse d'obturation, mise au point manuelle, choix des objectifs physiques). Camera2 est obligatoire pour un usage professionnel. |
| Codec vidéo matériel | AMediaCodec (Android) ; Media Foundation MFT + D3D11 (Windows), NVENC/QSV/AMF via FFmpeg en option | x264/x265 logiciels | Le codage matériel est obligatoire pour la consommation et la chaleur. x264 et x265 sont sous GPL, ce qui est incompatible avec un produit fermé sans licence commerciale. |
| GPU | **OpenGL ES 3.1** (Android), **Direct3D 11** (Windows), derrière une petite abstraction `IGpuDevice` maison | Vulkan, bgfx, wgpu, Diligent | GLES 3.1 est le dénominateur le plus fiable sur Android, y compris en entrée de gamme. D3D11 est l'API la mieux intégrée aux décodeurs et encodeurs Windows. Vulkan pourra être un backend futur. |
| Transport local | **SRT** (libsrt) + MPEG-TS | WebRTC, RTP maison, NDI | Voir §3. |
| Contrôle | WebSocket sur TLS 1.3, JSON versionné | gRPC, MQTT | Traçable et lisible. Un navigateur ou un module Bitfocus Companion pourra s'y connecter plus tard. |
| Multiplexage et sorties réseau | **FFmpeg libavformat** (LGPL, sans options GPL ni nonfree) | GStreamer | Une seule bibliothèque multimédia, pas deux. FFmpeg couvre FLV/RTMP(S), MP4 fragmenté, MKV et MPEG-TS. |
| Audio d'entrée/sortie | Oboe/AAudio ; WASAPI | OpenSL ES, PortAudio | Faible latence native. |
| Traitements audio | DSP maison (biquads, compresseur, limiteur, gate) + **RNNoise** (débruitage) + rééchantillonneur speexdsp ou libsamplerate | WebRTC APM complet | Contrôle total et licences permissives. |
| Codec audio du transport | **Opus** (libopus) | AAC | Libre de redevances, trames de 10 ms, qualité transparente à 192 kb/s et plus. |
| Codec audio des sorties | AAC (encodeur de la plateforme ; aac natif FFmpeg en repli) | — | Exigé par RTMP, YouTube et Facebook. |
| Graphismes et titres | **ThorVG** (vectoriel + Lottie) + **FreeType/HarfBuzz** (texte), rastérisés en texture quand le contenu change | Skia | Plus léger que Skia et capable de lire des animations Lottie pour les lower thirds. **[À VALIDER en spike]** |
| QR code | zxing-cpp | ML Kit | Indépendant des services Google. |
| Découverte | mDNS/DNS-SD via les API système (NSD sur Android, DnsServiceRegister/DnsServiceBrowse sur Windows) + balise UDP de repli | Bonjour SDK | Aucune bibliothèque tierce. |
| Coffre à secrets | Android Keystore (AES-GCM) ; Windows DPAPI / Credential Manager | Fichier chiffré maison | Clé matérielle quand elle existe. |
| Stockage de projet | Fichiers JSON versionnés + médias | SQLite, MySQL | Aucun besoin relationnel. Lisible, exportable et différenciable avec git. |

### 2.2 Ce que je ne recommande pas

- **Un moteur fondé sur un navigateur** (WebRTC + canvas). Il est séduisant pour l'interface mais introduit des copies, une gestion de latence opaque et peu de contrôle sur les encodeurs.
- **Transmettre des JPEG ou des captures d'écran.** C'est exclu par le cahier des charges, et à juste titre.
- **Un framework audiovisuel tout-en-un (GStreamer) en plus de FFmpeg.** Deux piles multimédia doublent les surfaces de bugs et les licences à suivre.

---

## 3. Protocole de transmission vidéo locale

### 3.1 Comparatif

| Critère | **SRT (live)** | WebRTC | RTP/UDP maison | NDI |
|---|---|---|---|---|
| Correction d'erreurs | Retransmission (ARQ), très efficace en LAN où le temps aller-retour est de 2 à 10 ms | NACK + FEC + PLI | À écrire soi-même | Propriétaire |
| Latence | Configurable (paramètre `latency`, fenêtre fixe) | Variable (gigue adaptative) | Totalement maîtrisée | Faible |
| Contrôle du débit | **Aucun en mode live** : notre régulateur doit le faire à partir des statistiques SRT | Intégré (GCC), mais il réduit seul la résolution et le débit, ce qui pose problème en production | À écrire | Intégré |
| Qualité constante | Oui, nous gardons la main | Le moteur arbitre lui-même | Oui | Oui |
| Chiffrement | AES-128/256 intégré | DTLS-SRTP | À écrire | Selon version |
| Poids et intégration | ~1 Mo, C++, Android et Windows | libwebrtc est très lourde (plusieurs dizaines de Mo de build), son API évolue souvent | Léger | SDK fermé |
| Interopérabilité | Excellente : FFmpeg, OBS, vMix, encodeurs matériels | Navigateurs | Aucune | Écosystème NDI |
| Licence | **MPL-2.0** | BSD | — | Propriétaire, conditions de marque **[À VÉRIFIER]** |

### 3.2 Décision **[DÉCISION PROPOSÉE]**

**ZuLink = SRT live + MPEG-TS + canal de contrôle WebSocket séparé.**

- **Sens de connexion** : la caméra est l'appelante (*caller*) et émettrice ; la régie est à l'écoute (*listener*) sur **un seul port UDP** (par défaut 7401). Le `streamid` SRT identifie le flux, par exemple `zu:v1;dev=<deviceId>;s=main|proxy|ic`. Ce schéma fonctionne derrière un point d'accès mobile et ne demande qu'une règle de pare-feu côté Windows.
- **Charge utile** : MPEG-TS contenant la vidéo H.264 (High profile) ou H.265 (Main, si l'émetteur et le récepteur le supportent tous deux) et l'audio Opus 48 kHz. Le PTS de chaque paquet est exprimé dans la **base de temps de la régie** (voir §5).
  - Effet bénéfique : **l'enregistrement ISO est un simple remultiplexage** du flux reçu, sans réencodage.
  - Second effet : un flux caméra peut être lu par `ffplay` ou OBS pour le diagnostic.
- **Double flux par caméra** :
  - `main` : qualité antenne, par exemple 1080p30 en H.264 à 8–12 Mb/s, décodé seulement quand la caméra est en PGM, en PVW, en ISO ou en Replay ;
  - `proxy` : 360p ou 540p à 15–30 i/s, 0,6–1,5 Mb/s, toujours décodé pour le Multiview.
  - La régie peut **suspendre** le flux main d'une caméra inactive pour économiser le Wi-Fi et le décodage, puis le **réactiver** quand elle passe en PVW. Une image-clé est demandée immédiatement à la reprise.
  - **Limite** : la reprise du flux main ajoute un délai (handshake déjà établi + image-clé), estimé à environ 1 à 2 GOP. **[À MESURER]** C'est pourquoi l'option « main toujours actif » reste proposée quand le réseau le permet.
- **Paramètres de départ [À MESURER en Phase 1]** : latence SRT 80 ms en Wi-Fi (40 ms en Ethernet) ; GOP de 1 s ; profil faible latence (pas d'images B) ; encodeur en CBR ou en VBR contraint ; intra-refresh en option si le SoC le supporte.

### 3.3 Régulation de débit (ABR) côté caméra

- Toutes les 250 ms, le régulateur lit les statistiques SRT : `msRTT`, `pktSndLoss`, `pktRetrans`, occupation du tampon d'émission, `mbpsBandwidth` estimée.
- Politique AIMD :
  - descente rapide (−20 à −30 %) si le tampon grossit ou si les retransmissions dépassent un seuil ;
  - remontée lente (+5 % toutes les 2 s) jusqu'au plafond fixé par la régie.
- Le changement de débit se fait en direct (`PARAMETER_KEY_VIDEO_BITRATE`), sans redémarrer l'encodeur.
- **Paliers de dernier recours** : changement de résolution (avec redémarrage de l'encodeur et coupure courte) **uniquement si l'opérateur l'autorise**. La régie peut verrouiller la qualité d'une caméra à l'antenne.
- **Paquets trop tardifs** : SRT abandonne les paquets dont la date de livraison est dépassée (*too-late packet drop*). Le décodeur signale l'erreur et la régie demande une image-clé par le canal de contrôle.

### 3.4 Autres flux

| Flux | Transport | Remarque |
|---|---|---|
| Retour vers les moniteurs | SRT, la régie est à l'écoute et le moniteur appelle avec `s=pgm` ou `s=mv` | Encodé une seule fois, envoyé à N moniteurs |
| Intercom de la régie vers les caméras | SRT avec faible latence (30–40 ms), Opus 20 ms, ou UDP Opus avec FEC intégrée **[À COMPARER en spike]** | Un bus dédié, jamais routable vers PROGRAM (invariant I-3) |
| Push-to-talk de la caméra vers la régie | Piste audio intercom séparée dans le flux de la caméra | Distincte de l'audio de scène |
| Entrées externes (RTSP, RTMP, SRT) | libavformat | Hors chemin des caméras Zu |
| Évolution vers des caméras distantes par Internet | WebRTC ou SRT via relais | Phase future, voir le fichier 04 |

---

## 4. Communication entre caméras et régie

### 4.1 Canaux et ports (valeurs par défaut, configurables)

| Canal | Protocole | Port | Sens |
|---|---|---|---|
| Annonce de la régie | mDNS `_zu-studio._tcp` | 5353 | Régie → réseau |
| Balise de repli | Diffusion UDP | 7402 | Régie → réseau, toutes les 2 s |
| Contrôle | WebSocket + TLS 1.3 | TCP 7400 | Client → Régie |
| Médias | SRT | UDP 7401 | Caméra/moniteur → Régie |
| API de télécommande externe (Companion, Stream Deck) | WebSocket + TLS, jeton | TCP 7400, chemin `/api` | Externe → Régie |

### 4.2 Appairage et sécurité de session

1. La régie crée une **session** : nom, identifiant, code d'accès optionnel à 6 chiffres, certificat TLS auto-signé de la régie.
2. **Découverte**, par l'une des voies suivantes :
   - mDNS avec la propriété TXT `name`, `sid`, `fp` (empreinte du certificat) et `ver` ;
   - balise UDP ;
   - **QR code** contenant `zu://<ip>:<port>?sid=…&fp=…&t=<jeton à usage unique>` ;
   - code de session ;
   - adresse IP manuelle.
3. La caméra se connecte au canal de contrôle et **vérifie l'empreinte**, obtenue par le QR code ou présentée à l'opérateur. Elle présente sa clé d'appareil, générée au premier lancement et stockée dans le Keystore.
4. La régie affiche « **Nouvelle caméra : Pixel 8 — Accepter / Refuser** ». Une fois acceptée, l'appareil est inscrit dans le projet avec un rôle (Cadreur) et un nom (CAM 03).
5. La régie remet une **phrase de passe SRT propre à l'appareil et à la session**, utilisée pour le chiffrement AES du flux média.
6. **Reconnexion** : un appareil connu est réadmis automatiquement si sa clé correspond. La **révocation** supprime sa clé et ferme immédiatement ses flux.

### 4.3 Messages de contrôle (extrait)

Enveloppe commune :
`{ "v":1, "id":"<uuid>", "type":"...", "rev":<révision attendue|null>, "ts":<horloge régie>, "body":{…} }`

| Type | Sens | Rôle |
|---|---|---|
| `hello` / `welcome` | ↔ | Négociation de version, des capacités, du rôle |
| `caps.report` | C → R | Capacités de la caméra : objectifs, plages ISO/vitesse/mise au point, codecs, résolutions, nombre d'encodeurs simultanés |
| `clock.ping` / `clock.pong` | ↔ | Synchronisation d'horloge (§5) |
| `stream.config` | R → C | Résolution, cadence, débit plafond, codec, flux main actif ou non |
| `stream.keyframe` | R → C | Demande d'image-clé |
| `tally.set` | R → C | `program`, `preview`, `idle`, `warning` |
| `cam.control` | R → C | Zoom, exposition, mise au point, objectif, torche, micro, enregistrement local |
| `cam.state` | C → R | État effectif après application (jamais supposé) |
| `telemetry` | C → R | Toutes les 1 s : i/s réelles, débit, RTT, pertes, batterie, état thermique, stockage |
| `intercom.msg` | ↔ | Message rapide, instruction visuelle |
| `state.delta` | R → clients | Correctif d'état révisionné |
| `cmd.*` | clients → R | Commandes de production (cut, auto, scène, couche, audio…) |
| `cmd.ack` / `cmd.reject` | R → client | Accusé de réception, avec motif en cas de rejet (révision périmée, droit insuffisant, doublon) |

**Principe** : une commande caméra n'est **jamais supposée appliquée**. L'interface de la régie affiche l'état **rapporté** par la caméra (`cam.state`). Par exemple, si le zoom demandé est ×3 mais le maximum est ×2, l'interface affiche ×2.

### 4.4 Machine à états d'une caméra (vue de la régie)

```
PENDING_APPROVAL ─accepter→ CONNECTING ─handshake SRT ok→ LIVE_SIGNAL
     │refuser                    ▲                         │ perte > 500 ms
     ▼                           │                         ▼
  REJECTED                RECONNECTING ◀──────────── SIGNAL_LOST (tally orange)
                                 │ échec > N min (configurable)
                                 ▼
                              OFFLINE (reste dans le projet)
```

- La reconnexion est menée par la caméra, avec un délai exponentiel plafonné à 2 s pour rester réactif en LAN.
- La **stratégie de continuité** s'applique dès l'état `SIGNAL_LOST` si la caméra est à l'antenne (voir le fichier 03, §R-continuité) : conserver la dernière image pendant N ms, puis basculer vers la caméra de secours, l'image d'attente ou la scène de secours.

### 4.5 Contraintes Android côté caméra

- **Service de premier plan** de type `camera|microphone`, obligatoire à partir d'Android 14 ; écran maintenu allumé ; luminosité réduite automatiquement pour limiter la chaleur.
- `WifiManager.WifiLock` en mode `WIFI_MODE_FULL_LOW_LATENCY` (API 29+) pour désactiver l'économie d'énergie du Wi-Fi, qui est une source majeure de gigue. `MulticastLock` est utilisé seulement pendant la découverte.
- Exclusion des optimisations de batterie demandée à l'utilisateur, avec explications.

---

## 5. Stratégie de synchronisation audio et vidéo

### 5.1 Horloge maître

- La **régie est l'horloge maître**. Sa base de temps est le compteur monotone de la régie en microsecondes, noté T_R.
- Chaque caméra estime son décalage `offset` et sa dérive `drift` par rapport à T_R :
  - échanges `clock.ping`/`clock.pong` à 4 horodatages, comme NTP ;
  - 4 par seconde pendant les 10 premières secondes, puis 1 par seconde ;
  - **filtre sur le RTT minimal** : on ne garde que les échanges les plus rapides, car la gigue Wi-Fi fausse les autres ;
  - régression linéaire glissante pour estimer la dérive.
- **Précision visée** : ±2 ms en Wi-Fi stable. **[À MESURER]** C'est largement sous le seuil de perception du décalage lèvres-son, d'environ ±20–40 ms.

### 5.2 Horodatage à la capture (et non à l'envoi)

- **Vidéo** : `SENSOR_TIMESTAMP` de Camera2, dans la base CLOCK_BOOTTIME si `TIMESTAMP_SOURCE_REALTIME`. Sur les appareils `UNKNOWN`, une calibration de repli est appliquée et l'appareil est signalé dans la supervision. La conversion vers T_R donne le PTS du MPEG-TS.
- **Audio** : `AAudioStream_getTimestamp` (ou `AudioRecord.getTimestamp`) pour dater le premier échantillon de chaque bloc, puis conversion vers T_R.
- Conséquence : la vidéo et l'audio d'une même caméra sont alignés **à la source**, quelle que soit la latence d'encodage.

### 5.3 Restitution à retard commun

- La régie fonctionne avec un **retard de restitution D** : une image ou un échantillon capturé à l'instant t est présenté à PROGRAM à l'instant **t + D**.
- **D** = max(latence de bout en bout observée de chaque source active) + marge. Il est :
  - calculé automatiquement, par exemple 120 ms ;
  - plafonné par une valeur de projet ;
  - modifiable par l'opérateur ;
  - **jamais modifié brutalement à l'antenne** : uniquement par glissement lent (±1 ms/s) ou sur commande explicite.
- Une source trop lente pour D (sa latence dépasse D) est signalée en orange plutôt que d'imposer sa latence à toutes les autres.
- **Correction par source** : un décalage A/V manuel de −200 à +500 ms par source compense les cas qu'aucune horloge ne voit (micro de console filaire, son de salle).

### 5.4 Horloge du programme

- **Le mixeur audio est le métronome**. Il fonctionne sur l'horloge du périphérique audio de sortie ou sur une horloge logicielle à 48 kHz si aucun périphérique n'est actif.
- Le compositeur vidéo produit une image toutes les 1/fps **en temps de programme**, asservi à cette horloge. L'encodeur reçoit des PTS strictement réguliers : aucune dérive A/V ne peut apparaître dans l'enregistrement ou le flux diffusé.
- **Choix de l'image pour chaque source** : la dernière image dont le PTS est ≤ (instant de rendu − D).
  - Si la cadence de la source est différente de celle du programme, l'image est répétée ou sautée (pas d'interpolation).
  - Les sources à 24 i/s dans un programme à 25 i/s sont acceptées, avec une saccade documentée. Il est recommandé d'aligner les cadences.

### 5.5 Dérive audio des sources distantes

- Le quartz de chaque téléphone dérive : une dérive de 50 ppm (valeur d'ordre de grandeur), soit 50 µs par seconde, représente 180 ms par heure. Il faut la corriger.
- Chaque source audio distante passe par :
  - un **tampon de gigue** ;
  - un **rééchantillonneur asynchrone** dont le rapport est ajusté doucement (boucle de régulation) pour garder le tampon à sa cible. Le rééchantillonnage est inaudible si le rapport varie lentement.
- L'audio local (cartes son USB) passe par le même mécanisme dès qu'il n'est pas l'horloge maître.

### 5.6 Mesure (outil intégré dès la Phase 1)

- **Mire de synchronisation** : la régie affiche un compteur en millisecondes et un flash noir/blanc avec un « bip » simultané.
- La caméra filme l'écran de la régie. La régie compare l'instant d'affichage et l'instant de retour dans PROGRAM : c'est la **latence glass-to-glass mesurée**, plus le décalage A/V.
- Cet outil fait partie du produit (menu Supervision → Calibration), et pas seulement du banc de test.

---

## 6. Stratégie d'utilisation du GPU

### 6.1 Chemin d'une image, sans copie CPU

**Android**

```
Décodeur AMediaCodec ──▶ Surface ──▶ SurfaceTexture (texture GL_TEXTURE_EXTERNAL_OES)
                                           │ (aucune copie, échantillonnage YUV direct)
                                           ▼
              Compositeur GLES 3.1 : passes par couche ─▶ FBO PROGRAM (RGBA8, 1080p)
                                           ├─▶ FBO CLEAN (si utile)
                                           ├─▶ FBO PREVIEW
                                           └─▶ FBO MULTIVIEW (résolution d'affichage)
FBO PROGRAM ──▶ EGLSurface du Surface d'entrée de l'encodeur AMediaCodec (rendu direct)
FBO PGM/PVW/MV ──▶ textures présentées à l'interface (SurfaceProducer Flutter)
```

**Windows**

```
Décodeur D3D11VA / MF ──▶ ID3D11Texture2D NV12 (tableau de textures du décodeur)
                                 │ vues SRV Y et UV, conversion couleur dans le shader
                                 ▼
          Compositeur D3D11 ─▶ RT PROGRAM (RGBA8) ─▶ passe RGB→NV12 (shader) ─▶ encodeur
                                                    (MF MFT D3D11-aware ou NVENC/QSV/AMF)
          RT PGM/PVW/MV ─▶ texture partagée (handle DXGI) ─▶ interface Flutter
          RT PROGRAM ─▶ swapchain plein écran sur un 2e moniteur (sortie projecteur)
```

### 6.2 Règles du compositeur

- Un seul **fil de rendu** possède le contexte GPU. Les décodeurs remettent leurs textures par une file sans verrou (SPSC) ; le fil de l'interface n'y touche jamais.
- **Ne rendre que le nécessaire** :
  - CLEAN n'est rendu que si un enregistrement ou une sortie l'utilise ;
  - PREVIEW n'est rendu que si une interface ou un moniteur le regarde ;
  - MULTIVIEW est rendu à la résolution de l'écran et à une cadence réduite (par exemple 15 i/s) si le budget est serré.
- **Shaders par couche** :
  - transformation affine (position, échelle, rotation) et rognage ;
  - opacité ;
  - correction colorimétrique : luminosité, contraste, saturation, température, dans l'espace linéaire si le budget le permet ;
  - chroma key en espace YCbCr, avec suppression de débordement (*spill*) et adoucissement des bords ;
  - masque ;
  - LUT 3D (texture 3D de 33³, désactivée automatiquement sur les GPU faibles).
- **Transitions** : un shader qui mélange les cibles de rendu A (PGM) et B (PVW) avec une progression `t` contrôlée par AUTO, la T-BAR ou une macro. CUT, FADE, DISSOLVE, WIPE (motifs), SLIDE, ZOOM et noir ne coûtent qu'une passe supplémentaire pendant la transition.
- **Stinger** : vidéo avec matte (alpha) placé **côte à côte dans le même flux** (format « packed alpha »), car les décodeurs matériels gèrent rarement l'alpha natif. Le point de coupe est défini par l'utilisateur.
- **Graphismes** : les titres et les bandeaux sont rastérisés en texture (ThorVG/FreeType) **uniquement quand leur contenu change**. Les animations d'entrée et de sortie sont des transformations GPU, gratuites pour le CPU. L'horloge et le compte à rebours sont redessinés une fois par seconde sur une petite zone. Les animations Lottie sont rastérisées à la cadence de l'animation, avec un coût CPU borné et mesuré.
- **Couleur** : programme en SDR BT.709, plage limitée (*limited range*) pour les sorties. Les sources HDR (HLG/PQ) des téléphones sont **forcées en SDR à la capture** pour la version 1.

### 6.3 Ce qui reste volontairement sur CPU

- Histogramme et zebra côté caméra : calculés **sur GPU** dans le rendu de prévisualisation. Seul un histogramme réduit (256 cases) est relu.
- Miniatures des projets et des médias.
- Rastérisation des graphismes (rare, voir ci-dessus).

---

## 7. Performances sur Android et Windows

### 7.1 Budget Manager

Au démarrage puis en continu, Zu établit un **profil de capacités** :

| Mesure | Source |
|---|---|
| Décodeurs matériels : instances maximales, performance par résolution | `MediaCodecInfo` (`getMaxSupportedInstances`, `getSupportedPerformancePoints`, API 29+) ; DXVA/MF sur Windows |
| Encodeurs simultanés | Interrogation de l'API + essai réel au premier lancement (les informations déclarées par les constructeurs sont parfois fausses) |
| GPU | Micro-banc de 2 secondes : N passes de composition 1080p |
| Thermique | `PowerManager.getThermalHeadroom` (API 30+) et `getCurrentThermalStatus` (API 29+) ; capteurs Windows si disponibles |
| Réseau | Débit de lien Wi-Fi, bande de fréquences, RSSI ; débit SRT estimé |

Il en déduit un **plan de décodage** et une **échelle de dégradation**, appliquée dans cet ordre et sans jamais toucher PROGRAM en premier :

1. réduire la cadence de rendu du Multiview (30 → 15 → 10 i/s) ;
2. réduire la résolution des proxys demandée aux caméras ;
3. geler les vignettes des caméras hors PGM/PVW (dernière image + compteur audio en direct) ;
4. désactiver CLEAN si aucune sortie ne l'utilise, ainsi que les effets coûteux (LUT, débruitage) avec alerte ;
5. **en dernier recours seulement**, et après alerte et confirmation, réduire la qualité de PROGRAM.

### 7.2 Répartition des fils d'exécution

| Fil | Priorité | Règle |
|---|---|---|
| Audio temps réel (callback Oboe/WASAPI) | Temps réel | Aucune allocation, aucun verrou, aucune E/S ; communication par anneaux SPSC |
| Rendu GPU (compositeur) | Haute | Possède le contexte GPU |
| Décodeurs (1 par source, gérés par la plateforme) | Haute | Remise des textures sans verrou |
| Réseau SRT (réception et émission) | Haute | Pool limité |
| Encodeurs et multiplexeurs de sortie | Haute | 1 fil par sortie (fichier, destination) |
| Plan de contrôle (état, commandes, WebSocket) | Normale | File de commandes sérialisée |
| Journalisation et supervision | Basse | Asynchrone, tampon circulaire |
| Interface Flutter | Normale | Ne fait **aucun** traitement média |

### 7.3 Particularités Android

- Contrôle du **thermique** dès la conception : au-delà d'un seuil de `ThermalHeadroom`, le mode caméra réduit d'abord la luminosité de l'écran et la cadence de sa prévisualisation, puis le débit, puis alerte la régie.
- Les SoC limitent souvent la combinaison « résolution × encodeurs simultanés ». L'option double flux (main + proxy) est vérifiée **par un essai réel**, avec repli en flux unique si l'essai échoue ; la régie redimensionne alors elle-même pour le Multiview.
- **Disparités des constructeurs** (Samsung, Xiaomi, Tecno/Infinix très répandus en RDC) : une **liste de quirks** versionnée, par modèle, alimentée par la télémétrie de test.

### 7.4 Particularités Windows

- Choix de l'encodeur par ordre de préférence configurable : NVENC → QSV → AMF → MF (générique) → openh264 logiciel en ultime recours, avec alerte.
- Les cartes NVIDIA grand public limitent le nombre de sessions NVENC simultanées : le Budget Manager doit en tenir compte pour ISO + PGM + CLEAN + moniteurs. **[À VÉRIFIER selon la version du pilote]**
- Moniteurs multiples : la sortie plein écran de PROGRAM sur un 2e écran (projecteur, écran LED) est une fenêtre D3D native gérée par le cœur, et non par Flutter.
- Gestion de l'alimentation : demande d'empêcher la mise en veille (`SetThreadExecutionState`) pendant la production.

---

## 8. Structure des moteurs

Chaque moteur expose une interface C++ (`I<Nom>Engine`), publie ses événements sur l'Event Bus, reçoit ses ordres par le Command Bus et rapporte ses métriques au Monitoring Engine. **Aucun moteur n'appelle directement l'interface.**

| Moteur | Responsabilité | Entrées → Sorties | Notes |
|---|---|---|---|
| **Camera Engine** | Capture Camera2, contrôles manuels, rendu GL vers la prévisualisation et les surfaces d'encodeur ; zebra, peaking, histogramme ; rotation et miroir | Capteur → surfaces encodeur + prévisualisation | Capacités exposées par `caps.report` ; les contrôles absents ne sont pas affichés |
| **Network Discovery Engine** | mDNS, balise UDP, QR code, sessions connues | — → liste de régies et d'appareils | |
| **Video Transport Engine** | Sockets SRT, multiplexage et démultiplexage TS, ABR, statistiques | Paquets encodés ↔ réseau | |
| **Audio Transport Engine** | Opus encodage/décodage, tampon de gigue | PCM ↔ paquets | Partage la socket SRT de la caméra |
| **Synchronization Engine** | Horloge maître ou esclave, offset et dérive, retard D, rapports de rééchantillonnage | Horodatages → instants de présentation | |
| **Video Decoder Engine** | Décodeurs matériels, plan de décodage, reprise sur erreur, demandes d'image-clé | Paquets → textures horodatées | |
| **GPU Compositor Engine** | Rendu de PGM, CLEAN, PVW, MV ; effets ; transitions ; tick vidéo | Textures + graphe de scène → cibles de rendu | |
| **Scene Engine** | Modèle des scènes et des couches (locales et globales), édition à chaud, modèles | Commandes → graphe de scène immuable par image | Copie-sur-écriture : le rendu ne voit jamais un état à moitié modifié |
| **Graphics Engine** | Titres, lower thirds, horloges, textes défilants, Lottie, rastérisation | Modèles + données → textures | |
| **Transition Engine** | CUT, AUTO, T-BAR, stinger, durées, courbes | Commandes → progression `t` | |
| **Audio Mixer Engine** | Canaux, bus (PGM, Monitor/PFL, ISO, Intercom isolé), effets, compteurs, AFV | PCM horodaté → bus | Métronome de la régie (§5.4) |
| **Encoder Engine** | Un encodeur par profil distinct, paquets partagés par comptage de références | Cibles de rendu + bus audio → paquets | |
| **Recording Engine** | PGM, ISO (remultiplexage), CLEAN ; MP4 fragmenté ou MKV ; segmentation ; espace disque ; récupération | Paquets → fichiers | |
| **Streaming Engine** | Une connexion par destination (RTMP, RTMPS, SRT, RTMP étendu), file bornée, reconnexion | Paquets → réseau | Isolement des pannes |
| **Multistream Engine** | Orchestration des 3 destinations, mode direct ou relais, encodage partagé | Config → instances du Streaming Engine | Maximum 3 |
| **Intercom Engine** | Push-to-talk, groupes, messages, retour casque | Micros régie/caméras ↔ bus intercom | Jamais vers PGM (I-3) |
| **Remote Control Engine** | Serveur WebSocket, sessions de clients, rôles, API externe | Clients ↔ Command Bus | Même API que l'interface locale |
| **Project Engine** | Schéma, migrations, sauvegarde automatique, récupération, import/export | État ↔ disque | |
| **Monitoring Engine** | Métriques, seuils, alertes, journal d'événements, rédaction des secrets | Métriques → alertes et journaux | |
| **Security Engine** | Clés d'appareil, appairage, droits, coffre à secrets, révocation | — | |
| **Media Player Engine** (ajout) | Lecture de fichiers, playlists, fin de média → action | Fichiers → textures + PCM | Décodage matériel |
| **Replay Engine** (ajout) | Tampon circulaire de paquets par caméra, clips, ralenti | Paquets → décodeur dédié | |
| **Budget Manager** (ajout) | Profil de capacités, plan de décodage, dégradation | Métriques → consignes | Transversal |

### 8.1 Modèle d'état et commandes

- `ProductionState` est un arbre immuable : projet, sources, scènes, couches, bus audio, sorties, appareils, tally. Chaque modification produit une nouvelle révision.
- Les commandes sont **idempotentes** grâce à leur `id` et **optimistes** grâce à `rev` : par exemple, `cmd.transition.auto {rev: 1841}` est rejetée si l'état est déjà en révision 1842 et que la commande n'est pas commutative. Les commandes commutatives (volume, mute) sont acceptées quelle que soit la révision.
- Un **verrou de transition** empêche deux AUTO simultanés provenant de deux télécommandes : la deuxième commande est rejetée avec le motif `transition_in_progress`.
- Chaque commande est journalisée avec son auteur, ce qui fournit un audit de production.

### 8.2 Arborescence de dépôt proposée (pour le moment du code)

```
zu/
  core/                 C++20 — moteurs, sans dépendance de plateforme
    include/zu/…        interfaces I*Engine, HAL
    src/engines/…
    tests/              tests unitaires (GoogleTest) + bancs
  platform/
    android/            Kotlin (Camera2, services) + JNI/NDK (MediaCodec, EGL/GLES, Oboe)
    windows/            D3D11, Media Foundation, WASAPI, DPAPI, mDNS
  app/                  Flutter — interfaces (Camera, Régie Simple/Pro, Monitor, Remote)
  relay/                Serveur relais multistream (Linux)
  tools/                Banc de latence, générateur de charge, injecteur de pertes réseau
docs/zu/                Ce dossier + ADR (décisions d'architecture)
```
