# 04 — Plan de développement, tests, configuration matérielle, évolutions

Couvre les points 15 à 18 du cahier des charges.

---

## 15. Plan détaillé de développement

### 15.1 Règles de passage entre phases

- Chaque phase se termine par une **porte de validation** : les critères ci-dessous sont mesurés sur la matrice d'appareils, avec un rapport écrit (valeurs réelles, appareils, conditions réseau).
- **Rien n'est démarré sur la phase N+1 tant que la porte N n'est pas franchie.**
- **Non-régression** : chaque porte réexécute automatiquement les tests de toutes les portes précédentes.
- **Ordre des plateformes (validé)** : Zu Desktop (Windows) d'abord ; Zu Camera (Android, mode Caméra seul) en parallèle, comme source du signal ; Zu Android complet en Phase 9. Le Core est compilé pour Android en CI dès le premier jour.
- **Efforts indicatifs** : ils supposent une équipe de 3 développeurs seniors (C++/Windows-GPU pour la régie, C++/Android pour Zu Camera, interface/Flutter) et 1 testeur à mi-temps. Ce sont des ordres de grandeur, **pas des engagements**. Ils seront révisés après la Phase 0, qui sert précisément à réduire l'incertitude.

### PHASE 0 — PREUVES TECHNIQUES (ajoutée) · ~4 à 6 semaines

Prototypes jetables, chacun avec une question précise et un critère de réussite :

| Spike | Question | Critère de réussite |
|---|---|---|
| P0-1 | Camera2 → rendu GL → 2 encodeurs (main + proxy) → SRT : est-ce viable sur 5 téléphones, dont un d'entrée de gamme ? | Flux stables pendant 30 min, pas d'erreur d'encodeur, température relevée |
| P0-2 | SRT + MPEG-TS sur Wi-Fi 5 GHz : quelle latence et quelle stabilité ? | Latence glass-to-glass mesurée par la mire ; distribution sur 30 min (médiane et 99e centile) |
| P0-3 | Décodage matériel → texture → composition → encodage matériel, **sans copie CPU**, **sur Windows** (D3D11/MF ; NVENC, QSV et AMF testés) | Profilage confirmant l'absence de relecture CPU ; nombre maximal de flux 1080p et 360p décodés |
| P0-4 | Flutter **Windows** : afficher 3 textures D3D11 partagées (PGM, PVW, MV) à 30 i/s, plus une fenêtre native plein écran sur un 2e moniteur | Aucune copie cachée, latence d'affichage ajoutée ≤ 1 image **[À MESURER]** ; sinon bascule vers Qt Quick |
| P0-5 | Synchronisation d'horloge et horodatages Camera2 | Erreur de synchronisation mesurée sur 1 h ; liste des appareils `UNKNOWN` |
| P0-6 | ThorVG/FreeType pour un lower third animé | Coût CPU par image mesuré |

**Livrable** : un rapport de mesures et les ADR définitives (technologie d'interface, paramètres SRT, appareils de référence).

### PHASE 1 — FIRST SIGNAL · ~8 à 10 semaines

- **Cœur** : squelette du Core, HAL, Event Bus et Command Bus, journalisation avec rédaction des secrets.
- **Zu Camera (Android)** : Camera Engine (contrôles de base), double encodage, émission SRT/TS, audio Opus, horodatage.
- **Découverte** : mDNS, QR code, IP manuelle, appairage avec acceptation par la régie.
- **Régie Windows** minimale : réception SRT, décodage D3D11, affichage dans Flutter, lecture audio WASAPI, règle de pare-feu Windows à l'installation.
- **Outils** : mire et calibration de latence intégrées, ABR, reconnexion automatique, télémétrie caméra.
- **Porte** :
  - 1 caméra vers 1 régie pendant 2 h sans interruption ;
  - latence et synchronisation A/V mesurées et publiées ;
  - reconnexion après coupure Wi-Fi de 10 s, sans redémarrage manuel.

### PHASE 2 — MULTICAMERA CORE · ~8 à 10 semaines

- **Caméras** : N caméras, plan de décodage, Budget Manager v1.
- **Régie** : Multiview, PREVIEW/PROGRAM, CUT, tally (orange compris), retard D commun.
- **Continuité** : stratégie de perte de caméra.
- **Porte** :
  - 4 caméras pendant 4 h sur le PC minimal ;
  - 8 caméras (dont des caméras simulées) sur le PC recommandé ;
  - tally correct à 100 % (sur 1 000 commutations automatisées) ;
  - mémoire stable.

### PHASE 3 — VIDEO MIXER · ~10 à 12 semaines

- Compositeur complet : couches, transformations, rognage, opacité, couches globales.
- Scènes : CRUD, duplication, ordre, import/export.
- Éditeur WYSIWYG dans PVW.
- Transitions CUT, AUTO, T-BAR, FADE, DISSOLVE, WIPE, SLIDE, ZOOM, noir ; PiP et dispositions multicaméras.
- Images, logos, titres simples ; sortie plein écran sur 2e écran.
- **Porte** : scène de 8 couches à 1080p30 sans image perdue sur la configuration recommandée, pendant 2 h.

### PHASE 4 — AUDIO ENGINE · ~8 semaines

- Mixeur multipiste : gain, mute, solo/PFL, pan, compteurs crête et LUFS.
- Effets : EQ, compresseur, limiteur, gate, RNNoise.
- Décalages A/V, rééchantillonnage asynchrone, AFV, mode console fixe, monitoring casque.
- Entrées USB, cartes son et console.
- **Porte** : décalage A/V ≤ ±20 ms **[À MESURER]** sur toutes les sources pendant 4 h ; aucun craquement audio (comptage des sous-alimentations du tampon = 0).

### PHASE 5 — RECORDING & STREAMING · ~8 à 10 semaines

- Encoder Engine avec partage des paquets.
- Enregistrement PGM en MP4 fragmenté ou MKV : segmentation, contrôle de l'espace disque, récupération après interruption.
- Diffusion RTMP/RTMPS/SRT vers 1 à 3 destinations : files bornées, reconnexion, statistiques.
- Coffre à secrets.
- **Porte** :
  - 3 destinations + enregistrement pendant 4 h ;
  - coupure forcée d'une destination sans aucun effet sur les autres ni sur l'enregistrement ;
  - fichier lisible après arrêt brutal.

### PHASE 6 — PRODUCTION TOOLS · ~12 semaines

- Bibliothèque de médias et playlists ; titres avancés et bibliothèque de modèles.
- Chroma key, correction colorimétrique.
- Projets complets et modèles de projets.
- Contrôle distant des caméras ; contrôles pro et intercom côté Zu Camera ; modes Monitor et Remote **sur desktop** (un 2e PC ou un portable).
- Intercom (push-to-talk, groupes, messages).
- Webcams USB et cartes d'acquisition (Windows en priorité), entrées RTSP/RTMP/SRT, capture d'écran.

### PHASE 7 — ADVANCED STUDIO · ~12 semaines

- Instant Replay, ISO (remultiplexage), Clean Feed, enregistrement local sur caméra.
- Macros, raccourcis, MIDI, API publique et module Bitfocus Companion (qui ouvre la porte au Stream Deck).
- Serveur relais multistream.
- LUT, stinger, source page Web (Windows).

### PHASE 8 — STABILISATION PROFESSIONNELLE · ~10 à 12 semaines

- Campagnes d'endurance, de charge, de pertes réseau, de surchauffe et de récupération.
- Optimisation énergétique ; audit de sécurité ; documentation utilisateur et technique.
- Signature du code ; installateur Windows (MSIX ou MSI) ; Zu Camera sur Play Store (et APK signé pour la bêta) ; programme bêta en conditions réelles (cultes, conférences).

### PHASE 9 — ZU ANDROID COMPLET · ~16 à 20 semaines

- **Backends Android de la régie** : décodage AMediaCodec vers texture OES, compositeur GLES 3.1 (implémentation Android de `IGpuDevice`), encodage via surface d'entrée, Oboe côté régie, Budget Manager avec contraintes thermiques de la tablette.
- **Interface tactile** : régie Simple (téléphone et tablette) et régie Pro (tablette), à partir des écrans Flutter du desktop adaptés au toucher.
- **Modes Monitor et Remote** sur téléphone.
- **Fusion** de Zu Camera dans le binaire à 4 modes (ou maintien de deux applications : décision à prendre en fin de Phase 8).
- Sortie sur 2e écran Android (API Presentation).
- **Porte** :
  - tablette de référence : 4 caméras pendant 4 h en mode Pro ;
  - téléphone de référence : 2 à 3 caméras en mode Simple ;
  - non-régression complète du desktop.

**Ordre de grandeur cumulé (indicatif)** :
- Phases 0 à 5 (**Zu Desktop exploitable** + Zu Camera : multicaméra, mixage, audio, enregistrement, multistreaming) : **environ 11 à 14 mois**. Le gain par rapport au plan précédent vient du fait qu'une seule régie est développée.
- Phases 0 à 8 (desktop stabilisé et distribué) : **environ 22 à 28 mois**.
- Phase 9 (Zu Android complet) : **+4 à 5 mois**, soit **environ 26 à 33 mois** au total, avec l'équipe supposée.

Avec une équipe plus petite, ces durées s'allongent à peu près proportionnellement.

---

## 16. Tests par étape

### 16.1 Outillage de test transversal (construit en Phase 1)

- **Banc de latence** : mire de la régie filmée par la caméra, plus une option photodiode sur Arduino pour une mesure indépendante du logiciel.
- **Émulateur de réseau** : Linux `tc netem` sur un routeur de test, pour injecter pertes, gigue, limitation de débit et coupures.
- **Caméras simulées** : générateur de flux SRT/TS avec horodatages réalistes, pour la charge à 16 sources et plus (sans 16 téléphones).
- **Endurance automatisée** : script de production qui exécute des commutations, des transitions, des titres et des REC/LIVE en boucle pendant 8 h, avec relevé de la mémoire, des descripteurs, des objets GPU et des images perdues.
- **CI** : compilation Android et Windows, tests unitaires, ASan et UBSan sur le Core, analyse statique, inventaire des licences.

### 16.2 Matrice par phase

| Phase | Tests fonctionnels | Tests de robustesse | Mesures publiées |
|---|---|---|---|
| 0 | Chaque spike, avec son critère | — | Latence, décodages maximum, coût GPU, coût des titres |
| 1 | Découverte (mDNS, QR, code, IP), acceptation et refus, reconnexion de session connue | Coupure Wi-Fi 1 s, 10 s et 60 s ; perte de 1 %, 5 % et 10 % ; gigue de 50 ms ; changement de point d'accès | Latence glass-to-glass (médiane et 99e centile), décalage A/V, température/batterie par heure |
| 2 | Tally sur chaque état ; PVW/PGM ; CUT ; Multiview | Débranchement d'une caméra à l'antenne (stratégie de continuité) ; 16 caméras simulées ; 1 000 CUT aléatoires | Images perdues ; mémoire sur 4 h ; temps de bascule de secours |
| 3 | Chaque type de couche et de transformation ; chaque transition ; T-BAR ; import/export de scène | Modification de scène pendant une transition ; 50 couches ; changement de scène rapide (10/s) | Coût GPU par couche et par transition |
| 4 | Chaque effet ; AFV ; console fixe ; PFL ; décalages | Dérive volontaire (caméra à +100 ppm simulée) ; source qui disparaît puis revient | Décalage A/V sur 4 h ; dépassements du tampon audio = 0 |
| 5 | REC seul, LIVE seul, REC + LIVE ; 1, 2 ou 3 destinations ; arrêt individuel | Coupure Internet ; serveur qui refuse ; disque plein ; `kill -9` pendant REC → lecture du fichier | Débit et stabilité par destination ; temps de reconnexion |
| 6 | Playlists et fin → action ; chroma ; projets (création, duplication, import/export, migration) ; droits des rôles ; intercom | Commandes concurrentes depuis 3 télécommandes ; révocation pendant le direct ; intercom jamais présent dans PGM (analyse automatique du signal) | Latence de l'intercom |
| 7 | Replay (5, 10, 15, 30 s, ralenti) ; ISO ; Clean ; macros ; MIDI ; relais | Perte du relais ; macro interrompue ; ISO avec caméra qui se reconnecte | Décalage d'alignement des ISO entre eux |
| 8 | Recette complète par cas d'usage (culte, conférence, match…) | Endurance 8 h × 5 ; chambre chaude ou soleil ; 15 appareils ; récupération après crash ; audit de sécurité | Rapport de qualification final par configuration matérielle |
| 9 | Toute la matrice des phases 2 à 7 rejouée sur la tablette et le téléphone utilisés comme régie | Thermique de la tablette-régie sur 4 h ; interruption par l'OS (appel, mise en veille, changement de réseau) | Nombre de caméras qualifiées par appareil-régie |

**Tests de non-régression des invariants (§3 du README)** : I-1 à I-8 ont chacun au moins un test automatisé, exécuté à chaque version.

---

## 17. Configuration matérielle

Les valeurs ci-dessous sont des **hypothèses de départ**. La Phase 0 et la Phase 2 les transformeront en configurations **qualifiées et mesurées**.

### 17.1 Téléphone caméra

| | Minimale **[HYPOTHÈSE]** | Recommandée **[HYPOTHÈSE]** |
|---|---|---|
| OS | Android 10 (API 29) | Android 13+ |
| SoC | Encodeur H.264 matériel 1080p30, 2 instances | Milieu de gamme supérieur ou haut de gamme récent (Snapdragon 7/8, Dimensity 8000/9000, Exynos/Tensor récents) |
| RAM | 3 Go | 6 Go+ |
| Caméra | Camera2 LIMITED (contrôles réduits) | Camera2 FULL ou LEVEL_3 |
| Réseau | Wi-Fi 5 (802.11ac) 5 GHz | Wi-Fi 6 |
| Stockage | 8 Go libres (si enregistrement local) | 64 Go+ |
| Accessoires | Chargeur pendant la production | Alimentation USB-C, support avec ventilation, casque filaire pour l'intercom |

### 17.2 Régie Android (tablette) — concerne la Phase 9

| | Minimale **[HYPOTHÈSE]** | Recommandée **[HYPOTHÈSE]** |
|---|---|---|
| Usage | Mode Simple, 2 à 3 caméras | Mode Pro, 4 à 6 caméras |
| SoC | Milieu de gamme récent | Haut de gamme récent (classe Snapdragon 8 Gen 2+ / Dimensity 9200+) |
| RAM | 6 Go | 12 Go |
| Écran | 10" | 11 à 13" |
| Réseau | Wi-Fi 5 en 5 GHz | Adaptateur USB-C vers Ethernet relié au routeur |
| Sortie | — | USB-C DisplayPort ou HDMI pour un 2e écran (selon le modèle) |

### 17.3 Régie Windows

| | Minimale **[HYPOTHÈSE]** | Recommandée **[HYPOTHÈSE]** |
|---|---|---|
| OS | Windows 10 22H2 64 bits | Windows 11 |
| CPU | 4 cœurs / 8 fils récent | 8 cœurs+ |
| RAM | 8 Go | 16 à 32 Go |
| GPU | D3D11 avec codage et décodage H.264 matériels (graphique intégré Intel récent ou équivalent) | GPU dédié NVIDIA (NVENC) ou AMD récent |
| Stockage | SSD, 100 Go libres | SSD NVMe dédié aux enregistrements (ISO) |
| Réseau | Ethernet gigabit vers le routeur | Idem + 2e carte pour l'accès Internet de diffusion |
| Écrans | 1 × 1080p | 2 écrans (régie + sortie PROGRAM) |

### 17.4 Réseau de production (recommandé)

- **Routeur ou point d'accès Wi-Fi 6 dédié à la production**, sans autres clients ; 5 GHz ; canal de 80 MHz choisi après un scan ; isolation des clients **désactivée** ; pas de maillage (mesh) pendant la production.
- La régie est **câblée**. L'Internet de diffusion est séparé si possible (routeur 4G/5G ou fibre sur une deuxième interface).
- **Débit montant Internet** nécessaire : somme des débits des destinations × 1,5 de marge en mode direct ; un seul flux × 1,5 en mode relais.

---

## 18. Possibilités d'évolution

1. **Caméras distantes par Internet** : invités à distance, reporter terrain, via WebRTC ou SRT et le serveur relais. L'architecture du Transport Engine le permet déjà.
2. **iOS** comme caméra, puis comme régie : le cœur C++ est réutilisable, avec un backend AVFoundation, VideoToolbox et Metal.
3. **macOS et Linux** pour la régie : backends VideoToolbox/Metal et VAAPI/Vulkan.
4. **Backend Vulkan** pour les effets avancés sur Android haut de gamme.
5. **NDI** en entrée et en sortie (sous réserve de la licence).
6. **Contrôle PTZ** (VISCA sur IP) des caméras motorisées.
7. **Sous-titrage en direct et traduction** (reconnaissance vocale sur l'appareil, langues locales).
8. **Recadrage et suivi automatique du sujet**, ainsi qu'un réalisateur automatique (suggestion de caméra selon l'orateur actif) — en assistance uniquement, jamais sans contrôle humain.
9. **Graphismes pilotés par des données** : scores sportifs alimentés par une source externe, résultats d'élections, conducteur (*rundown*) importé.
10. **Intégration xGO** : comptes, projets synchronisés, relais xGO LIVE NEXT, publication des replays — **à concevoir à partir des spécifications réelles de ces systèmes**.
11. **Contrôleurs matériels Zu** : un pupitre physique simple (boutons + T-BAR) sur microcontrôleur, branché en USB-MIDI.
12. **HDR et 10 bits** pour la production haut de gamme, quand les plateformes de diffusion et le matériel le permettront de façon fiable.
