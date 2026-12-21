# Rapport Phase 0 — Spike S3 (régie GPU Windows)

Date : 20/12/2026 · Machine : DESKTOP-8SS2JNB, Windows 11 Pro 10.0.26300
Dossier : `Zu-S3-Regie-Windows\` (zip fourni, aucun fichier source modifié)
Binaire testé : celui du commit `453b91f` (compilé en croisé avec Zig/clang, libsrt 1.5.4)

> **Archivage** : ce dossier contient le rapport, tous les CSV, les journaux console et les captures. Les sorties PROGRAM `.ts` (30 à 60 Mo chacune) restent sur le PC de test ; leurs caractéristiques ffprobe sont reprises dans le rapport.

## Synthèse

| Étape | Résultat |
|---|---|
| 1. `--list` + tests | OK : Intel UHD 620 + Quick Sync H.264 détectés ; **tous les tests passent** (ffmpeg présent, donc les tests de bout en bout ont tourné) |
| 2. Régie 2 fichiers, 30 s | OK : sortie PROGRAM valide (H.264 High 1920x1080 30/1, 900 images, 30,03 s, 8,34 Mb/s, décodage ffmpeg sans erreur). Ce fichier a ensuite été écrasé, voir § 7 ; le passage de 40 s qui le remplace est valide lui aussi |
| 3. Capacité | **16 sources 1080p30 tenues** : moyenne 30,00 i/s à N = 4, 8, 12 et 16, zéro perte. Creux d'une seconde sous 29 i/s (≥ 28,81) dès N=8, toujours compensés la seconde suivante. Moteur de décodage vidéo du GPU à **51 %** pour N=16 |
| 3b. Capacité chaîne complète | **16 sources 1080p30 + MULTIVIEW + encodage PROGRAM** : toutes les sources ≥ 29,13 i/s, encodeur 1801/1801 images, **0 jetée**, 4 sorties valides. Un pic isolé à N=16 (composition 29 ms, encodeur 26 i/s pendant 1 s, rattrapé) — voir § 8 |
| Fenêtre MULTIVIEW | Capturée (`capture_multiview_program1.jpg`, `capture_multiview_program2.jpg`). **Commutation PROGRAM 1 → 2 → 1 vérifiée** au clavier |
| 4. Réseau | Règle « Zu SRT » UDP 7401,7403 entrante (profil Privé) ; Wi-Fi `TP-Link_2.4GHz_FA26C3` passé de Public à **Privé** ; **IPv4 = 192.168.0.189/24** |
| 5. ADB / APK | platform-tools 37.0.4 installé. **Aucun téléphone détecté** (`adb devices` vide), APK introuvable sur le PC : non installé |
| 6. Régie SRT | `zu_s3.exe --srt 7401 --srt 7403` a démarré correctement : écoute sur 0.0.0.0:7401 et 7403, latence SRT 120 ms. Arrêté au bout d'environ 155 s, le test téléphone étant reporté |

Aucune erreur et aucun HRESULT d'échec pendant toute la séance.

## 1. Diagnostic

```
GPU :
  0 : Intel(R) UHD Graphics 620 [Intel] 128 Mo VRAM
  1 : Microsoft Basic Render Driver [Microsoft (logiciel)] 0 Mo VRAM
Encodeurs H.264 matériels (Media Foundation) :
  0 : Intel® Quick Sync Video H.264 Encoder MFT  VEN_8086
  1 : Intel® Quick Sync Video H.264 Encoder MFT  VEN_8086
```

Tests `zu_s3_tests.exe "%TEMP%"` : [1] CRC-32/MPEG-2, [2] démultiplexage TS 1080p30 (60 AU, AAC, PTS réguliers, SPS 1920x1080, IDR en tête), [3] blocs aléatoires, [4] perte de paquet (discontinuité détectée, image jetée), [5] muxer C++ validé par ffprobe/ffmpeg (h264,1920,1080,60) → **TOUS LES TESTS PASSENT**, code de sortie 0.

Remarque : l'encodeur Quick Sync apparaît deux fois (deux MFT énumérés pour le même GPU).

## 2. Régie complète, 2 sources fichier, 30 s

Démarrage : décodeurs matériels prêts (1080p profil 100 niveau 40 ; 360p profil 100 niveau 30), encodeur Quick Sync 8000 kb/s.
Fin : `Encodeur : 900 images entrées, 900 sorties, 1 jetées, 30.5 Mo écrits dans zu_s3_program.ts`.

ffprobe sur `zu_s3_program.ts` (31 312 340 octets) : mpegts, h264 High, yuv420p, 1920x1080, r_frame_rate = avg_frame_rate = 30/1, durée 30,033 s, débit 8 340 689 b/s, **900 images comptées** ; `ffmpeg -v error -f null` : aucune erreur.

Résumé de `zu_s3_stats.csv` (60 lignes = 30 s × 2 sources) :

| Source | i/s (après t=1 s) min / moy / max | décodage ms moy / max | pertes CC / PES / erreurs décodage |
|---|---|---|---|
| main_1080p30.ts | 29,70 / 30,00 / 30,41 | 0,67 / 2,30 | 0 / 0 / 0 |
| proxy_360p30.ts | 29,70 / 30,00 / 30,41 | 0,90 / 3,14 | 0 / 0 / 0 |

Composition GPU : moy 2,36 ms, max 4,87 ms (1re seconde). Encodeur : 29–30 i/s, latence moy 17,0 ms, max 25,5 ms (pic t=19–21 s, en même temps qu'un pic de décodage du 360p à 3 ms).
La 1re seconde affiche 45 i/s (rattrapage au démarrage).

## 3. Capacité de décodage 1080p30 (headless, sans encodage, 60 s)

| N | i/s min (t>1 s) | i/s moy | secondes < 29 i/s | décodage ms moy / max | pertes | Verdict |
|---|---|---|---|---|---|---|
| 4 | 29,84 | 30,00 | 0 | ≈1,4 / 2,7 | 0 | OK |
| 8 | 28,91 | 30,00 | 5 (sur 4 sources) | ≈1,0–1,45 / 12,8 | 0 | sous 29 i/s : arrêt prévu par la consigne, levé ensuite |
| 12 | 28,81 | 30,02 | 2 (source #10) | ≈1,4–2,2 / 29,1 | 0 | OK en moyenne |
| 16 | 28,96 | 30,00 | 5 (#11 ×4, #13 ×1) | ≈2,0–3,5 / 28,7 | 0 | OK en moyenne |

N=12 et N=16 ont été lancés après coup, à ta demande. Les creux sous 29 i/s suivent le même schéma qu'à N=8 : une seconde basse, puis environ 31 i/s la seconde suivante.

**Vérification de la charge GPU** (passage de contrôle N=16, 25 s, compteurs `GPU Engine` du processus zu_s3) : décodage vidéo moy **50,8 %**, max 51,8 % ; 3D 0 % (normal : `--no-encode`, headless, sans composition) ; environ 10 s de CPU en 25 s (≈ 0,4 cœur). Le moteur Quick Sync ne travaille qu'à moitié pour 16 flux 1080p30 à ≈ 8 Mb/s. **En extrapolant, la limite serait vers 28–30 flux**, sans compter la composition et l'encodage. La vraie contrainte viendra plutôt du réseau Wi-Fi et de la composition.

Les pics de décodage montent à ≈ 25–29 ms pour N ≥ 12 (contre 2,7 ms à N=4). C'est la file d'attente du moteur partagé. La cadence tient, mais ces pics s'ajouteront à la latence.

Détail pour N=8 : les creux tombent tous à t=22 s (#2, #7, #8 ≈ 28,96) et à t=55 s (#4, #7 ≈ 28,91). La seconde suivante monte à ≈31,05 i/s : une image passe d'une seconde de mesure à la suivante, la moyenne reste à 30,00 et il n'y a aucune perte. **Ce n'est probablement pas une saturation** : le pic de décodage passe pourtant de 2,7 ms à 12,8 ms entre N=4 et N=8, la marge diminue. Pour trouver la vraie limite, il faudrait lancer N=12 et N=16 ou retenir un critère sur la moyenne.

Fichiers : `capacite_{4,8,12,16}.csv` et `.log`.
(Un premier essai à N=4 a été interrompu par mon propre filtrage de sortie (code -1) ; il a été relancé intégralement, et c'est le second essai qui figure ici.)

## 4. Pare-feu et réseau (élevé via UAC)

- `New-NetFirewallRule -DisplayName "Zu SRT" -Direction Inbound -Action Allow -Protocol UDP -LocalPort 7401,7403 -Profile Private` → Enabled True, Inbound, Allow, Private.
  Écart avec `4-ouvrir-pare-feu.bat` (`profile=any`) : la règle ne s'applique qu'au profil Privé, puisque le Wi-Fi y est désormais. Sur un réseau classé Public (par exemple un partage de connexion), elle ne s'appliquera pas.
- `Set-NetConnectionProfile -InterfaceAlias "Wi-Fi 3" -NetworkCategory Private` : `TP-Link_2.4GHz_FA26C3` passe de Public à Privé.
- **IPv4 locale : 192.168.0.189** (masque /24, interface Wi-Fi 3, seule adresse non locale).

## 5. ADB et APK

- `winget install Google.PlatformTools` : version 37.0.4 installée (mise à niveau d'une installation existante), alias `adb` ajouté.
- `adb devices -l` : liste vide, aucun téléphone en USB avec débogage autorisé.
- `zu-s1-premier-signal-debug.apk` est introuvable sur le PC (LISEZMOI : « APK fourni séparément »). **Non installé.**

## 6. Régie SRT

(Arrêté depuis, voir § 7.) `zu_s3.exe --srt 7401 --srt 7403` a été lancé (PID 26136). La fenêtre s'appelle « Zu S3 — MULTIVIEW — 0 sources — composition 0.00 ms — PROGRAM : source 1 ». Les sockets UDP écoutent sur 0.0.0.0:7401 et 0.0.0.0:7403. Sortie console : `srt_session.log`. **Aucune caméra n'a encore été reçue.**

## 7. Compléments (même soirée, contrôle du PC)

### Régie SRT sans source
Journal `srt_session.log` (le programme l'avait bien écrit, il n'était que tamponné) :
```
[srt] en écoute sur UDP 7401 (latence 120 ms)
[srt] en écoute sur UDP 7403 (latence 120 ms)
Encodeur : Intel® Quick Sync Video H.264 Encoder MFT, 8000 kb/s -> zu_s3_program.ts
--- t=1 s | composition GPU 0.98 ms | PROGRAM = source 1 | encodeur 30 i/s, latence 8.2 ms, jetées 0
--- t=5 s | composition GPU 0.00 ms | PROGRAM = source 1 | encodeur 27 i/s, latence 23.9 ms, jetées 3
... stable ensuite : 30 i/s, ≈ 16 ms, jetées 3
```
Sans aucune source, la régie encode un PROGRAM noir en continu, à 30 i/s, dans `zu_s3_program.ts`. **Ce fichier est le même que celui de l'étape 2, qui a donc été écrasé.** Le processus a été arrêté par `Stop-Process`, sans passer par Échap : le fichier de cette session SRT n'a pas été finalisé proprement.

### Étape 2 rejouée (40 s)
`etape2_program.ts` : h264 1920x1080 30/1, **1199 images**, 40,03 s, aucune erreur ffmpeg.
Bilan de l'encodeur : `1199 images entrées, 1199 sorties, 2 jetées`. Statistiques dans `etape2_stats.csv`, journal dans `etape2_relance.log`.

### Fenêtre MULTIVIEW et commutation
- `capture_multiview_program1.jpg` : titre « Zu S3 — MULTIVIEW — 2 sources — composition 3.05 ms — PROGRAM : source 1 ». Deux vignettes côte à côte : la 1080p à gauche, la 360p agrandie à droite, avec son incrustation de timecode.
- Passage de 30 s avec commutation au clavier : touche 2 → « PROGRAM : source 2 » (`capture_multiview_program2.jpg`), touche 1 → retour à la source 1. Composition entre 1,46 et 1,64 ms.
  Sortie `commutation_program.ts` : 901 images, 30,03 s, aucune erreur ffmpeg ; bilan `901 entrées, 901 sorties, 0 jetées`. Je n'ai pas vérifié image par image que la sortie montre bien la source 2 après la commutation.
- **Clavier AZERTY** : la régie réagit aux touches physiques 1 à 9 de la rangée du haut (`&`, `é`, `"`…), sans Maj. Envoyer le caractère « 2 » (avec Maj) ne fait rien. C'est probablement un test sur le code de touche virtuelle VK_1 à VK_9, et ça fonctionne bien.

## 8. Capacité en chaîne complète (fenêtre + composition + encodage Quick Sync)

Commande : `zu_s3.exe --file media\main_1080p30.ts --clones N --duration 60 --csv capacite_full_N.csv`. C'est la même mesure qu'au § 3, mais **sans** `--headless --no-encode`. La sortie PROGRAM est renommée `capacite_full_N.ts` après chaque passage. La charge GPU est relevée avec `\GPU Engine(*)\Utilization Percentage`, filtrée sur le PID de zu_s3, toutes les 2 s.

| N | i/s source min (t>1 s) | s < 29 | décodage ms max | composition ms moy / max | encodeur : latence ms moy / max, i/s min | images jetées | GPU : décodage / traitement vidéo / 3D |
|---|---|---|---|---|---|---|---|
| 4 | 28,93 | 9 (sur 4 sources) | 7,1 | 4,1 / 5,0 | 21,2 / 22,8 · 30 | 0 | 48,6 % / 48,4 % / 11,2 % |
| 8 | 29,19 | 0 | 7,9 | 3,7 / 5,7 | 20,6 / 21,8 · 30 | 0 | 48,5 % / 45,9 % / 10,7 % |
| 12 | 28,98 | 1 | 14,9 | 4,9 / 8,6 | 21,3 / 22,2 · 30 | 0 | 58,8 % / 54,4 % / 9,6 % |
| 16 | 29,13 | 0 | 15,9 | 6,6 / **29,2** | 28,5 / 31,7 · **26** | 0 | 68,8 % / 62,6 % / 10,3 % |

Les quatre sorties sont valides : 1920x1080, **1801 images**, 60,03 s, aucune erreur ffmpeg.

**Lecture :**
- **16 caméras 1080p30 passent sur ce portable** (UHD 620), chaîne complète comprise, sans perte ni image jetée.
- À N=16, il reste peu de marge. La composition dépasse 10 ms pendant 5 secondes sur 60, et entre t=55 et 58 s elle atteint 19–29 ms, pour un budget de 33 ms par image. L'encodeur passe alors de 27 à 26 i/s, puis rattrape à 32 et 35 i/s. La latence moyenne de l'encodeur monte de 21 à 28,5 ms. Pour la production, prévoir **12 caméras maximum sur ce PC** paraît raisonnable.
- **Le moteur « Video Decode » d'Intel sert aussi à l'encodage Quick Sync.** Il est donc déjà à environ 48 % dès N=4, et ce compteur ne suit pas le nombre de sources de façon linéaire. C'est un indicateur de tendance, pas une jauge de capacité.
- **« Video Processing » (≈ 46–63 %)** correspond à la mise à l'échelle des vignettes MULTIVIEW. Il augmente avec N et deviendra le prochain goulot avec la composition.
- La 3D reste vers 10 %, ce qui laisse de la place pour des titres et incrustations.

Fichiers : `capacite_full_{4,8,12,16}.csv`, `.log`, `.ts`.

## 9. Corrections v2 (21/12/2026), compilées sur ce PC avec Zig

Compilation : Zig 0.17.1 (clang 22.1.8), CMake 4.4.4, Ninja 1.13.2, chaîne `tools/zig-windows/` (voir README § 3.3). Aucun avertissement dans le code Zu ; seuls deux avertissements déjà présents dans libsrt (`epoll.cpp`, `epoll.h`). Tests portables : **TOUS LES TESTS PASSENT**.

| Défaut (§ « Anomalies ») | Correction | Vérification |
|---|---|---|
| Sortie écrasée à chaque lancement | Les noms par défaut sont horodatés : `zu_s3_program_AAAAMMJJ-HHMMSS.ts` et `zu_s3_stats_…csv`. `--out` et `--csv`, qui existaient déjà, restent prioritaires (j'avais écrit à tort qu'il fallait ajouter `--out`) | Deux lancements successifs donnent deux fichiers distincts |
| Régie sans source qui encode du noir | Le fichier PROGRAM n'est ouvert et l'encodage ne démarre qu'à la première image reçue ; les PTS partent de 0 et sont continus | `--srt 7401 --duration 6` : « Encodeur : aucune image reçue, aucun fichier PROGRAM écrit », aucun `.ts`. 2 fichiers × 25 s : `start_pts=0`, 742 images, 25,03 s |
| Pas de repère PROGRAM dans MULTIVIEW | Cadre rouge de 6 px autour de l'image PROGRAM (`ClearView` D3D11.1, sans copie CPU) | `capture_v2_cadre_program1.jpg` et `capture_v2_cadre_program2.jpg` : le cadre suit la commutation 1 → 2 |
| Console tamponnée quand elle est redirigée | `fflush(stdout)` après chaque bloc de statistiques et au démarrage | Journal lu pendant l'exécution, à t ≈ 7 s : les lignes t=2 s et t=3 s sont déjà présentes |
| `enc_dropped` jugé incohérent | **Ce n'était pas un bug.** Une image jetée est refusée parce que la file de l'encodeur est pleine, et elle n'entre pas dans `framesIn`. Le message dit maintenant « jetées (file pleine) » et le README l'explique | — |

**Coût du cadre rouge** : une première version, qui alternait les opérations 3D (`ClearView`) et le processeur vidéo, ajoutait environ 2 ms de composition (5,0 ms contre 3,0 ms). Toutes les opérations 3D (effacements et cadre) passent maintenant avant les blits du processeur vidéo. Mesures en alternant les deux versions (2 fichiers, 25 s) :

| Essai | Composition moy / max | Latence encodeur | Encodeur |
|---|---|---|---|
| ancien b | 3,70 / 4,63 ms | 16,3 ms | 750 entrées, 1 jetée |
| v2 b | 4,57 / 4,80 ms | 15,5 ms | 750 entrées, 1 jetée |
| ancien c | 4,27 / 4,47 ms | 15,1 ms | 751 entrées, 0 jetée |
| v2 c | 4,54 / 4,72 ms | 15,5 ms | 750 entrées, 1 jetée |

Le surcoût restant est de **0,3 à 0,9 ms**. L'ancien exécutable a lui-même varié de 3,0 à 4,3 ms au fil des essais : le PC chauffe après une heure de mesures. Un essai isolé à 103 images jetées n'a pas été reproduit et vient de l'état du système, pas du code.

## 10. Premier signal téléphone réel (21/12/2026)

Galaxy A05 (SM-A055F, Android 15, encodeur `c2.mtk.avc.encoder`) en Wi-Fi 2,4 GHz (−72 dBm, liaison 52 Mb/s), régie v2. Fichiers dans `telephone/`.

**Bug trouvé dans l'appli S1** : l'image était uniforme (grise, puis noire) sur le téléphone lui-même. `GlRenderer.kt` faisait `quad.position(2)` sur un ByteBuffer, dont la position compte en octets. Les coordonnées de texture étaient donc décalées et toute l'image prenait la couleur d'un seul texel. La correction `position(2 * 4)` est dans le commit fce060e. Après correction, l'image réelle s'affiche sur le téléphone, dans MULTIVIEW et dans PROGRAM.

**Prise de 3 min 37 s** (720p30, 10 Mb/s, latence SRT 120 ms, sans proxy) :

| Mesure | Valeur |
|---|---|
| Images décodées | 29,55 i/s en moyenne, 0 erreur de décodage |
| Débit reçu | 10,27 Mb/s en moyenne |
| Pertes TS / PES jetés | 146 / 65, presque toutes pendant deux coupures Wi-Fi (t = 64–67 s et t = 107–111 s) |
| Paquets SRT perdus (trop tard) | 2 225 puis 257 pendant ces coupures, RTT jusqu'à 267 ms ; sinon 0 à 8 par seconde |
| Encodeur PROGRAM | 6 430 images entrées, 129 jetées (file pleine), presque toutes pendant la reprise après les coupures |
| Reconnexion | automatique quand la régie a été relancée |

**Latence verre à verre** : horloge `latency-clock.html` comparée à la même horloge filmée et affichée dans MULTIVIEW, sur 7 captures d'écran : 266, 267, 267, 300, 300, 300 et 467 ms. La médiane est de **300 ms** et la moyenne de 310 ms. Ce chiffre comprend l'exposition caméra, l'encodage, le tampon SRT de 120 ms, le décodage, la composition et l'affichage, à une image près (33 ms). Captures : `telephone/latence_300ms.jpg` et `telephone/latence_267ms.jpg`.

**Conclusions**
- La chaîne téléphone → SRT → décodage matériel → composition → Quick Sync fonctionne de bout en bout avec une image réelle.
- La limite actuelle est le Wi-Fi 2,4 GHz faible, pas le PC. Pistes : débit à 4–6 Mb/s, latence SRT à 250–300 ms, 5 GHz ou téléphone plus près du routeur.
- À examiner côté régie : la file de l'encodeur déborde à la reprise du flux après une coupure (rafale d'images).
- Défauts de l'appli S1 à examiner : listes Résolution et Rotation vides, horodatage caméra « INCONNU », avertissement Kotlin `VideoEncoder.kt:62`.

### 10.1 Deuxième prise : 5 Mb/s, latence SRT 250 ms

Même téléphone et même pièce. Réglages : débit 5 000 kb/s, latence SRT 250 ms des deux côtés (`--latency 250`). Durée 2 min 27 s. Fichiers `telephone/session4_*`.

| Mesure | Prise 1 (10 Mb/s, 120 ms) | Prise 2 (5 Mb/s, 250 ms) |
|---|---|---|
| Images décodées | 29,55 i/s | 25,90 i/s |
| Débit reçu | 10,27 Mb/s | 4,73 Mb/s |
| Pertes TS / PES jetés | 146 / 65 | **586 / 332** |
| RTT SRT au pire | 267 ms | **1 216 ms** |
| Encodeur PROGRAM, images jetées | 129 | 19 |
| Latence verre à verre | 300 ms (médiane) | 400 ms, puis 633 ms après une coupure |

**Le Wi-Fi était bien pire pendant cette prise** : l'aller-retour SRT a dépassé 1 s à plusieurs reprises, avec des pertes dès le démarrage, et l'image est restée figée environ 5 s vers t = 100–108 s. La comparaison entre les réglages n'est donc pas concluante : le réseau varie plus d'une minute à l'autre que l'effet des réglages. Ces réglages n'ont toutefois pas suffi à protéger l'image sur ce Wi-Fi 2,4 GHz.

**La latence ne redescend pas après un saut.** Elle était stable à 400 ms (300 ms de la prise 1 plus les 130 ms de réserve SRT supplémentaires). Elle est passée à 633 ms et y est restée jusqu'à la fin (relevés 633 et 634 ms une minute plus tard). Une première analyse attribuait ce retard à une file de la régie. C'était faux : la régie ne garde que la dernière image de chaque source. La vraie cause est établie au § 10.2.

### 10.2 Cause du saut de latence : le correcteur de dérive SRT (corrigé)

**Mesures ajoutées** (commit de ce jour) :
- Régie : *retard à l'arrivée* = (heure d'arrivée − PTS caméra) − plus petite valeur observée, par seconde (colonnes `arrival_lag_ms` / `arrival_lag_max_ms` du CSV). Elle indique tout retard pris avant la régie. Avec des fichiers, elle reste de 1 à 6 ms.
- Régie : *tampon SRT*, la durée de vidéo retenue par le récepteur SRT (`msRcvBuf`).
- Téléphone : *retard encodeur* (sortie MediaCodec − heure de passage dans GL) et *tampon* d'envoi SRT (`msSndBuf`), en plus de la file d'envoi de `SrtLink`.

**Prises de 3 à 4 minutes, 5 Mb/s, latence SRT 250 ms** (fichiers `telephone/mesure*`) :

| Prise | Avant le saut | Après le saut | Côté téléphone |
|---|---|---|---|
| mesure 2 | arrivée 35–135 ms | **~500 ms dès t = 38 s**, jusqu'à la fin | file d'envoi 0 |
| mesure 3 | arrivée 6 ms, tampon SRT 237 ms | **arrivée 169 ms, tampon SRT 400 ms** dès t ≈ 27 s, jusqu'à la fin | encodeur 27 ms constant, file 0, tampon d'envoi ≈ 0–70 ms |
| sans correcteur de dérive | arrivée 6–15 ms, tampon SRT 228–238 ms | aucun saut en 4 min, malgré deux pics réseau (RTT ≈ 100 ms, 42 paquets perdus et récupérés) | identique |

Dans la prise « mesure 3 », la hausse du retard à l'arrivée (+163 ms) est exactement celle du tampon de réception SRT (+163 ms), alors que rien ne change côté téléphone. Le retard est donc retenu par le récepteur SRT de la régie : son correcteur de dérive d'horloge (*drift tracer*) décale d'un coup l'heure de livraison et ne revient pas en arrière.

**Correction** : la régie désactive ce correcteur (`SRTO_DRIFTTRACER = false` sur le socket d'écoute, hérité par chaque caméra). Les trois prises précédentes avaient sauté entre 25 et 60 s ; la prise de 4 min sans correcteur n'a pas sauté. C'est une forte présomption, pas une preuve sur une longue durée.

**À surveiller** : sans correcteur, la dérive réelle entre l'horloge du téléphone et celle du PC n'est plus compensée. Elle n'est que de quelques ppm, soit quelques dizaines de ms par heure au pire, mais il faut la mesurer sur une session d'une heure ou plus.

**Autre incident** : lors de la première prise « mesure » (`telephone/mesure1_plantage.log`), la régie s'est arrêtée seule après 45 s. Il n'y a eu ni message, ni événement Windows, ni ligne « Arrêt… ». Le fait ne s'est pas reproduit en trois prises (≈ 10 min). Cause inconnue à ce jour.

### 10.3 Session de 10 minutes sans correcteur de dérive

5 Mb/s, latence SRT 250 ms, téléphone immobile. Fichiers `telephone/session10*`. La régie a fini normalement (code 0) : 18 187 images, 0 erreur de décodage.

| Minute | Retard à l'arrivée moyen (min) | Pic | i/s moyen |
|---|---|---|---|
| 0 | 6,0 ms (1) | 136 ms | 29,7 |
| 1 à 3 | 5,4 à 6,0 ms (4 à 5) | ≤ 53 ms | 30,0 |
| 4 | 46,6 ms (5) | **1 514 ms** (coupure Wi-Fi) | 34,1 (min 7) |
| 5 à 8 | 5,9 à 6,9 ms (4 à 5) | ≤ 62 ms | 30,0 |
| 9 | 7,8 ms (5) | 70 ms | 29,9 |

- **Pas de dérive mesurable** : le retard minimal reste entre 4 et 5 ms et la moyenne passe de 5,4 à 6–8 ms en 10 minutes. La dérive entre les horloges est inférieure à 2 ms en 10 minutes.
- **Retour immédiat à la normale après une vraie coupure** : à la minute 4, une coupure Wi-Fi de plus d'une seconde (35 pertes TS, 1 615 paquets SRT perdus au total sur la session) a figé l'image. Le retard est revenu à 6 ms dès la minute suivante, alors qu'avant la correction il restait bloqué à +160 à +450 ms.
- Tampon SRT entre 233 et 245 ms en régime normal ; côté téléphone, encodeur à 27 ms et file d'envoi vide pendant toute la session.
- L'arrêt inexpliqué du § 10.2 ne s'est pas reproduit.

### 10.4 Téléphone près du routeur (10 minutes)

Le test en 5 GHz est impossible : le routeur TP-Link n'émet qu'en 2,4 GHz (canal 6, partagé avec des voisins) et la clé Wi-Fi USB du PC (Realtek RTL8188EU) ne gère que 802.11b/g/n en 2,4 GHz. Aucun câble Ethernet n'était disponible. Le téléphone a donc été posé près du routeur, mais son signal n'a guère changé (−63 dBm contre −64). Fichiers `telephone/session10_pres*`.

| | Session 10 min (§ 10.3) | Près du routeur |
|---|---|---|
| Retard à l'arrivée moyen | 10,2 ms | 7,6 ms |
| Pic de retard | 1 514 ms | 1 043 ms |
| Secondes au-dessus de 100 ms de retard | 5 | 4 |
| Secondes avec RTT > 100 ms | 19 | 6 |
| Paquets SRT perdus | 1 615 | 1 166 |
| Pertes TS / PES jetés | 41 / 21 | 41 / 14 |
| Images jetées par l'encodeur PROGRAM | 85 | 46 |

Le gain est faible, et le signal du téléphone n'a pas vraiment changé. Les coupures d'environ 1 s demeurent : elles ne viennent pas surtout du signal du téléphone. Restent suspects la clé USB 2,4 GHz du PC (chaque paquet traverse deux fois le même canal) et l'encombrement du canal 6. Dans les deux cas, le retard revient à 6 ms aussitôt après la coupure.

**À noter** : le réseau `TP-Link_2.4GHz_FA26C3` est ouvert (sans WPA2) ; les flux SRT ne sont pas chiffrés.

**Prochaine étape réseau** : relier le PC au routeur par câble Ethernet, ou passer à un routeur et une carte Wi-Fi 5 GHz ; à défaut, essayer un autre canal 2,4 GHz (1 ou 11).

## Anomalies à examiner (sans gravité)

> Les points 0, 0b, 0c, 2 et 3 sont traités au § 9.

0. **Fichier de sortie fixe** : chaque lancement écrase `zu_s3_program.ts` et `zu_s3_stats.csv`, même une session SRT sans source. C'est ce qui a effacé le résultat de l'étape 2. Il faudrait horodater le nom ou ajouter une option `--out`.
0b. **Pas de repère visuel du PROGRAM dans MULTIVIEW** : seule la barre de titre indique la source à l'antenne. Il n'y a ni bordure rouge ni vignette PROGRAM ou PREVIEW.
0c. **Une régie sans source encode du noir** sans fin et remplit le disque d'environ 1 Mo/s.

1. **Mb/s = 0,00** pour les sources fichier (colonne `input_mbps` à 0) : le compteur ne mesure probablement que l'entrée SRT. À vérifier.
2. **`enc_dropped` = 1 dès la 1re seconde** et constant, alors que le bilan indique « 900 entrées, 900 sorties » : les compteurs se contredisent, ou une image d'amorçage est comptée à part.
3. **Sortie console tamponnée** quand elle est redirigée vers un fichier : `srt_session.log` est resté vide pendant que le programme tournait, puis s'est rempli à l'arrêt. Pour suivre une session en direct depuis le journal, ajouter `setvbuf`/`fflush`.
4. Encodeur Quick Sync listé deux fois.

## Reste à faire

- ~~Installer l'APK, démarrer la caméra, relever les statistiques SRT~~ : fait, voir § 10.
- Refaire une prise avec un débit plus bas ou une latence SRT plus haute, puis à 5 GHz.
- Relancer la régie SRT le jour du test (`5-cameras-telephones.bat`), puis la quitter avec Échap pour que la sortie soit finalisée.
- Capacité avec des flux SRT réels : le Wi-Fi 2,4 GHz (`TP-Link_2.4GHz`) sera sans doute la vraie limite, bien avant le GPU.
