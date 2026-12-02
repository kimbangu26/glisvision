# 02 — Structure des menus et maquettes des interfaces

Couvre les points 9 et 10 du cahier des charges.

Les maquettes ci-dessous sont des **wireframes** : elles fixent la disposition, la hiérarchie et les comportements. La direction visuelle (typographie, palette exacte, iconographie) sera produite sous forme de maquettes haute fidélité après validation de ces structures.

---

**Maquettes visuelles (v0.1, 2 déc. 2026)** : canevas privé « Zu — Maquettes » sur claude.ai, contenant 27 planches :
- 15 écrans Zu Desktop (Windows) ;
- 6 écrans Zu Camera (Android) ;
- 4 écrans Zu Android (Phase 9) ;
- 2 composants (vignette vidéo avec tally, tranche audio).

La Régie PRO et la Régie SIMPLE y sont cliquables. Les wireframes ci-dessous restent la référence de structure.

## 9. Principes d'interface

- **Thème sombre de production.**
  - Fond `#0E0F12`, panneaux `#16181D`, bordures `#262A31`.
  - Couleurs **réservées au sens** : ROUGE = antenne/PGM/REC/LIVE, VERT = PVW, ORANGE = alerte, BLEU = sélection/focus de l'interface. Aucune décoration n'utilise ces couleurs.
- **Le tally est sacré** : les bordures rouges et vertes des vignettes sont visibles à 3 mètres.
- **Zones de toucher** d'au moins 48 dp. Les actions destructrices ou d'antenne demandent une **double action** : appui long, ou glissement pour « Démarrer le direct ».
- **Animations** limitées aux retours d'état (150 ms au plus). Aucune animation continue décorative, qui coûterait du GPU au détriment du programme.
- **Zéro rechargement** : toute l'interface est pilotée par les deltas d'état ; aucun écran n'est reconstruit en entier.
- **Raccourcis PC** affichés dans les infobulles. Exemples :
  - `1`–`9` : PVW caméra ;
  - `Ctrl+1`–`9` : CUT direct ;
  - `Espace` : CUT ;
  - `Entrée` : AUTO ;
  - `F1`–`F12` : macros ;
  - `Ctrl+R` : REC ;
  - `Ctrl+L` : LIVE (avec confirmation).
- **Multilingue** : français par défaut, anglais dès la version 1, lingala, swahili et portugais prévus par fichiers de traduction (ARB).

## 9.1 Arbre des menus

```
Accueil
├── Mode CAMÉRA
│   ├── Rechercher une régie (auto)  ·  Scanner QR  ·  Code de session  ·  IP manuelle
│   └── Écran caméra
│       ├── Réglages rapides : objectif, zoom, AF/MF, expo, WB, ISO, obturation, torche
│       ├── Assistance : grille, niveau, histogramme, zebra, peaking
│       ├── Format : résolution, i/s, codec (limité par la régie)
│       ├── Audio : micro, gain, push-to-talk
│       ├── Enregistrement local
│       └── Verrou des commandes
├── Mode STUDIO / RÉGIE
│   ├── Projets : nouveau · ouvrir · modèles · importer · récents · récupération
│   └── Régie (Simple ⇄ Pro)
│       ├── Sources : caméras Zu · caméra locale · USB/HDMI · IP/RTSP/RTMP/SRT · médias · écran · couleur · texte · web
│       ├── Scènes : créer · dupliquer · ordonner · modèles · import/export
│       ├── Couches : éditeur WYSIWYG · couches globales
│       ├── Titres : bibliothèque · éditeur · données rapides
│       ├── Transitions : type · durée · stinger
│       ├── Audio : mixeur · effets · AFV · routage · monitoring
│       ├── Médias : bibliothèque · playlists
│       ├── Replay
│       ├── Intercom
│       ├── Macros & raccourcis · contrôleurs (MIDI, Companion)
│       ├── Sorties : enregistrement (PGM/ISO/CLEAN) · diffusion (3 destinations) · moniteurs · 2e écran
│       ├── Supervision : appareils · régie · réseau · calibration A/V · journal
│       └── Réglages : appareils autorisés · rôles · sécurité · réseau · performances · langue
├── Mode MONITOR
│   └── Connexion → choix : PGM · PVW · caméra X · Multiview · audio · infos techniques
└── Mode TÉLÉCOMMANDE
    └── Connexion → panneau selon le rôle : caméras · transitions · audio · titres · médias · REC/LIVE · caméras distantes
```

---

## 10. Maquettes

### 10.1 Accueil (téléphone, portrait)

```
┌──────────────────────────────┐
│  ZU                    ⚙  FR │
│                              │
│  Que fait cet appareil ?     │
│                              │
│ ┌──────────────────────────┐ │
│ │ 🎥  CAMÉRA                │ │
│ │ Filmer et envoyer à une  │ │
│ │ régie                    │ │
│ └──────────────────────────┘ │
│ ┌──────────────────────────┐ │
│ │ 🎛  RÉGIE                 │ │
│ │ Mixer, enregistrer,      │ │
│ │ diffuser                 │ │
│ └──────────────────────────┘ │
│ ┌────────────┐┌────────────┐ │
│ │ 🖥 MONITOR  ││ 🎚 TÉLÉCOM. │ │
│ └────────────┘└────────────┘ │
│                              │
│  Dernière session :          │
│  « Culte dimanche » · Rejoindre│
└──────────────────────────────┘
```

### 10.2 Connexion d'une caméra

```
┌──────────────────────────────┐
│ ←  Rejoindre une régie        │
│                              │
│ Régies trouvées sur ce réseau│
│ ┌──────────────────────────┐ │
│ │ ● RÉGIE ÉGLISE   🔒  Wi-Fi 5G│
│ │   Culte dimanche · 3 cam. │ │
│ └──────────────────────────┘ │
│ ┌──────────────────────────┐ │
│ │ ● STUDIO-PC          Eth. │ │
│ └──────────────────────────┘ │
│                              │
│ [ ⌗ Scanner QR ]  [ 123 Code ] │
│ [ IP manuelle ]               │
│                              │
│ ⚠ Wi-Fi 2,4 GHz détecté :     │
│   qualité limitée. Voir conseils│
└──────────────────────────────┘
   → après la demande : « En attente d'acceptation par la régie… »
```

### 10.3 Mode Caméra (paysage, plein écran)

```
┌─────────────────────────────────────────────────────────────────────┐
│▌ROUGE = À L'ANTENNE (bordure de 12 px sur tout l'écran)             ▐│
│ CAM 02 · PODIUM   ● ANTENNE   1080p30 9,8 Mb/s  RTT 6ms  🔋72% 🌡OK  🔒│
│                                                                     │
│                                                                     │
│                ( image plein cadre, grille 3×3 optionnelle )        │
│                                                                     │
│            ┌──────────────────────────────┐                         │
│            │ 💬 RÉGIE : « Plan serré »     │ ← message intercom       │
│            └──────────────────────────────┘                         │
│ ▁▂▅▇▅▂ histo           ─── niveau ───                    ▮▮▮▯ audio │
│                                                                     │
│ [0.5×][1×][3×]  ZOOM ━━━●━━━   AF●/MF  EXPO ±0.3  WB 5600K  ISO A   │
│ [🔦] [🎙] [● REC local]  [PTT 🗣 maintenir pour parler]   [⚙] [🔒]    │
└─────────────────────────────────────────────────────────────────────┘
```

- Les contrôles indisponibles sur l'appareil **n'apparaissent pas**.
- 🔒 verrouille tout, sauf le push-to-talk. Le déverrouillage se fait par un glissement long.
- Si la régie pilote un réglage, celui-ci affiche un badge « R » et se fige localement jusqu'à ce que la régie le libère.

### 10.4 Régie Pro (tablette paysage ou PC 1920×1080)

```
┌──────────────────────────────────────────────────────────────────────────────────────────┐
│ ZU ▸ Culte dimanche   [Simple|PRO]   ⏱ 01:12:44   ● REC 01:10:02   ● LIVE 3/3   CPU 41% GPU 38% ⚠1 │
├──────────┬───────────────────────────────────────────────────────────────┬────────────────┤
│ SCÈNES   │          PREVIEW (vert)          │          PROGRAM (rouge)       │ PROPRIÉTÉS     │
│ ▸Intro   │ ┌──────────────────────────────┐ │ ┌────────────────────────────┐ │ [Couches][Titres]│
│ ▸Cam1    │ │                              │ │ │                            │ │ [Médias][Replay] │
│ ●Interview│ │       scène « Interview »    │ │ │     CAM 01 + logo + titre  │ │                │
│ ▸Double  │ │                              │ │ │                            │ │ ☰ Logo   👁 🔒   │
│ ▸Prés.   │ └──────────────────────────────┘ │ └────────────────────────────┘ │ ☰ Titre  👁     │
│ ▸Pause   │                                                                │ ☰ CAM 02 PiP 👁 │
│ ▸Fin     │  [ CUT ]  [ AUTO ]  ┃T-BAR┃  FADE ▾  0,8 s   FTB ■            │ ☰ CAM 01     👁 │
│ ＋ Scène  │                                                                │ X 1440 Y 760    │
├──────────┴───────────────────────────────────────────────────────────────┤ L 420  H 236    │
│ MULTIVIEW / SOURCES                                                       │ Opacité 100%   │
│ ┌─────────┐┌─────────┐┌─────────┐┌─────────┐┌─────────┐┌─────────┐       │ Rognage …      │
│ │▌CAM 01 ▐││ CAM 02  ││▌CAM 03 ▐││ CAM 04⚠ ││ VIDÉO 1 ││ PPT     │ ＋     │ Couleur …      │
│ │ ROUGE   ││         ││ VERT    ││ RTT 90ms││ 02:14 ▶ ││         │        │ Chroma …       │
│ │▮▮▮▯ 🔋80││▮▮▯ 🔋54 ││▮▮▮▮ 🔋91││▮▯ 🔋12! ││▮▮▯      ││         │        │                │
│ └─────────┘└─────────┘└─────────┘└─────────┘└─────────┘└─────────┘        │                │
├───────────────────────────────────────────────────────────────────────────┴────────────────┤
│ AUDIO  CAM01  CAM02  CAM03  CONSOLE  VIDÉO1  MUSIQUE │ MASTER  -14 LUFS │ AFV ○  MON 🎧 PFL   │
│        ▮▮▮    ▮▮     ▮      ▮▮▮▮     ▮▮      ▮       │  ▮▮▮▮            │                    │
│        ━●━    ━●━    ━●━    ━━●━     ━●━     ●━━     │  ━━●━            │ [M][S] par canal   │
├──────────────────────────────────────────────────────────────────────────────────────────┤
│ MACROS  [INTRODUCTION] [PAUSE PUB] [FIN] [+]      INTERCOM [🗣 TOUS] [CAM01] [CAM02] [💬]      │
└──────────────────────────────────────────────────────────────────────────────────────────┘
```

- Appui sur une vignette → PVW. Double appui → CUT direct (option désactivable).
- La T-BAR est un curseur vertical tactile, à haute résolution, qui pilote `t` en direct.
- L'édition WYSIWYG se fait **dans PREVIEW** : poignées, guides magnétiques, verrouillage. PROGRAM n'est jamais modifiable directement, sauf avec l'option « Éditer à l'antenne », qui affiche un avertissement rouge.

### 10.5 Régie Simple (tablette ou téléphone en paysage)

```
┌───────────────────────────────────────────────────────────────┐
│ ZU  Culte dimanche      [SIMPLE|Pro]       ● REC   ● LIVE      │
│ ┌───────────────────────────────────────────────────────────┐ │
│ │                                                           │ │
│ │                    PROGRAM (grand)                        │ │
│ │                                                           │ │
│ └───────────────────────────────────────────────────────────┘ │
│ ┌────────┐┌────────┐┌────────┐┌────────┐  ┌──────┐           │
│ │▌CAM 1 ▐││ CAM 2  ││ CAM 3  ││ VIDÉO  │  │ ＋    │           │
│ └────────┘└────────┘└────────┘└────────┘  └──────┘           │
│  Appuyer = passer à l'antenne (fondu 0,5 s)                    │
│ [ LOGO ⏻ ]  [ TITRE : « Pasteur … » ⏻ ]  [ 🎙 SON : Console ▾ ] │
│ [  ● ENREGISTRER  ]           [  ▶ DIFFUSER (glisser) ]        │
└───────────────────────────────────────────────────────────────┘
```

### 10.6 Supervision technique

```
┌────────────────────────────────────────────────────────────────────────────────┐
│ SUPERVISION                                    Alertes : ⚠ CAM04 batterie 12 % │
├────────┬────────┬──────┬────────┬──────┬───────┬──────┬──────┬──────┬────────┤
│ Source │ Résol. │ i/s  │ Débit  │ Lat. │ Pertes│ Audio│ Batt.│ Therm│ État   │
│ CAM 01 │1080p   │ 29.97│ 9.8 Mb │ 112ms│ 0.0 % │ -18dB│ 80 % │ OK   │ ● PGM  │
│ CAM 04 │ 720p ↓ │ 30.00│ 3.1 Mb │ 168ms│ 1.2 % │ -24dB│ 12 % │ CHAUD│ ⚠ ABR  │
├────────┴────────┴──────┴────────┴──────┴───────┴──────┴──────┴──────┴────────┤
│ RÉGIE  CPU 41%  GPU 38%  RAM 3.1/8 Go  Disque 212 Go (≈ 19 h REC)  Images perdues 0 │
│ Entrant 38 Mb/s  Sortant 18 Mb/s   Enc. PGM 22%   Direct 01:12:44   REC 01:10:02   │
│ DESTINATIONS  YouTube ● 6.0 Mb/s OK · Facebook ● reconnexion 2/∞ · Privé ● OK      │
│ [Calibration A/V]  [Exporter le journal]                                          │
└────────────────────────────────────────────────────────────────────────────────┘
```

### 10.7 Destinations de diffusion

```
┌──────────────────────────────────────────────────────────┐
│ DIFFUSION              Mode : (●) Direct  ( ) Relais    │
│ Profil d'encodage partagé : 1080p30 · H.264 · 6 Mb/s · AAC 160 │
│ ┌──────────────────────────────────────────────────────┐ │
│ │ ☑ YouTube     rtmps://a.rtmp.youtube.com/live2       │ │
│ │   Clé : ••••••••••••  [Remplacer]   Profil : partagé │ │
│ │   État : prêt          [▶ Démarrer]                  │ │
│ ├──────────────────────────────────────────────────────┤ │
│ │ ☑ Facebook    rtmps://…:443/rtmp/  Clé : •••••••     │ │
│ ├──────────────────────────────────────────────────────┤ │
│ │ ☐ Personnalisé (RTMP / RTMPS / SRT)                  │ │
│ └──────────────────────────────────────────────────────┘ │
│ Débit montant nécessaire : 12,3 Mb/s · Mesuré : 18 Mb/s ✓│
│ [ ▶ DÉMARRER TOUT ]                 [ ■ ARRÊTER TOUT ]   │
└──────────────────────────────────────────────────────────┘
```

- La clé n'est **jamais réaffichée** une fois enregistrée : elle peut seulement être remplacée.

### 10.8 Moniteur et télécommande (téléphone)

```
MONITOR                               TÉLÉCOMMANDE (rôle : Assistant)
┌──────────────────────────────┐      ┌──────────────────────────────┐
│ PGM ▾   ● LIVE 01:12:44       │      │ PVW: CAM 03     PGM: CAM 01   │
│ ┌──────────────────────────┐ │      │ ┌─────┐┌─────┐┌─────┐┌─────┐  │
│ │                          │ │      │ │CAM1 ││CAM2 ││CAM3 ││CAM4 │  │
│ │         PROGRAM          │ │      │ └─────┘└─────┘└─────┘└─────┘  │
│ │                          │ │      │ [  CUT  ]        [  AUTO  ]   │
│ └──────────────────────────┘ │      │ TITRES : [Pasteur][Chorale]   │
│ L ▮▮▮▮▮▯  R ▮▮▮▮▯  -14 LUFS  │      │ MÉDIAS : [Pub 1 ▶][Générique ▶]│
│ Prochain : CAM 03 (PVW)       │      │ 🎙 Console [M]   Musique [M]   │
│ ⏱ Rundown : Prédication 12:40 │      │ (REC / LIVE : non autorisé)    │
└──────────────────────────────┘      └──────────────────────────────┘
```

### 10.9 Mixeur audio — détail d'un canal (panneau latéral)

```
CAM 01 — micro téléphone       Source : flux Zu · Opus 48k
Gain  +6 dB   ─●──      Décalage A/V  +40 ms ─●─
HPF  80 Hz ☑   Gate  -50 dB ☐   Débruitage (RNNoise) ☐
EQ  [ 4 bandes paramétriques — courbe ]
Comp  seuil -18  ratio 3:1  att. 10ms  rel. 120ms   GR ▮▮▯
Pan  ─●─   Envoi : ☑ PGM  ☑ ISO  ☐ (Intercom : interdit par conception)
```
