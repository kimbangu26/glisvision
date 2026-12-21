# ZU — Régie vidéo multicaméra

**Par GLIS VISION**

Zu transforme un PC Windows et quelques téléphones Android en véritable régie de télévision. Les téléphones filment, le PC mélange les images, ajoute les titres et le logo, enregistre et diffuse en direct sur YouTube, Facebook ou un serveur privé. Il n'y a ni câble vidéo ni boîtier à acheter : tout passe par le Wi-Fi local.

Zu est pensé pour les églises, les conférences, les mariages, les concerts, les matchs, les interviews et les émissions de studio. Il se règle en deux minutes en mode **Simple** et se déploie en mode **Pro** pour les équipes.

---

## 1. Comment ça fonctionne

```
 [Téléphone Android]  Zu Camera ──┐
 [Téléphone Android]  Zu Camera ──┤   Wi-Fi local (SRT, chiffré)
 [Webcam, HDMI, écran, médias] ───┤
                                  ▼
                     ┌─────────────────────────┐
                     │   PC Windows : ZU RÉGIE │  mélange, titres, logo, son
                     └─────────────────────────┘
                        │        │          │
              Enregistrement   Direct      Monitor / Télécommande
              (PGM, ISO, Clean) (YouTube,   (autres PC, tablettes)
                                Facebook, SRT)
```

1. **Les caméras.** Sur chaque téléphone, on ouvre **Zu Camera**. Le téléphone trouve la régie tout seul (ou par QR code, ou par code à 6 chiffres) et envoie deux flux : un flux **principal** en 1080p30 pour l'antenne et un petit flux **proxy** en 360p pour les vignettes. Le téléphone affiche une bordure **rouge « À L'ANTENNE »** quand il est diffusé et **verte « PRÊT »** quand il est en préparation.
2. **La régie.** Le PC reçoit toutes les sources et les affiche en mosaïque (Multiview). Le réalisateur choisit la prochaine image (PREVIEW) puis l'envoie à l'antenne (PROGRAM) par une coupe ou une transition.
3. **Les sorties.** L'image PROGRAM, avec titres, logo et son, est compressée **une seule fois**, puis envoyée en même temps à l'enregistrement et à toutes les destinations du direct. La panne d'une destination n'arrête ni les autres ni l'enregistrement.

Toutes les images restent dans la carte graphique (décodage et encodage matériels : NVIDIA, Intel, AMD). Même un PC portable tient plusieurs caméras en 1080p.

---

## 2. L'écran d'accueil et les projets

- **« Bonsoir. Que produisons-nous ? »** Cet écran sert à créer un projet vierge, à partir d'un modèle ou à rouvrir une production.
- **Modèles de production prêts à l'emploi :**
  - **Culte** : 4 scènes, audio console fixe, logo permanent.
  - **Journal télévisé** : plateau, sujets, bandeau infos, défilant.
  - **Conférence** : orateur + présentation, image dans l'image (PiP).
  - **Mariage** : générique, musique, ISO activé.
  - **Concert** : 6 caméras, replay, AFV désactivé.
  - **Match de football** : score, chrono, replay 15 s.
  - **Interview** : 2 caméras + plan large, AFV.
  - **Émission studio** : plateau, invités, macros.
- **Projets récents** avec vignette, date, nombre de caméras et destinations.
- **Import / export** d'un projet complet (`.zupack`) et **ouverture d'un dossier**.
- **Reprise après coupure.** Si le PC s'éteint en pleine production, Zu propose « Reprendre la production » : les caméras sont reconnues et l'enregistrement est récupéré jusqu'à la dernière seconde.
- **Rôle de ce PC :** **Régie** (mixer, enregistrer, diffuser), **Monitor** (afficher le programme d'une régie) ou **Télécommande** (piloter une régie selon ses droits). Le rôle **Caméra** se trouve dans l'application Android Zu Camera.
- **Capacités détectées au démarrage :** carte graphique, encodeur, nombre de flux 1080p décodables, réseau, écrans, espace disque. Un bouton permet de relancer le test.
- **État du réseau de production :** ports ouverts, conseils (Wi-Fi 5 GHz dédié, régie câblée).

---

## 3. La Régie SIMPLE — pour tout le monde

Cet écran sert à faire une belle captation sans formation.

- **Une grande image « À L'ANTENNE »** avec le logo et le titre incrustés.
- **Les sources en dessous :** on touche une source et elle passe à l'antenne avec un fondu de 0,5 s. La case **« + Ajouter une caméra »** permet d'en ajouter une.
- **Habillage :**
  - **Logo** : affiché ou masqué en un clic.
  - **Titre** : affiché ou masqué, avec le texte modifiable directement (« Pasteur Jean Mabiala »).
- **Son :** choix de la source du son (console de l'église, caméra à l'antenne…) et vumètre avec niveau en LUFS.
- **Deux gros boutons :**
  - **ENREGISTRER / ARRÊTER L'ENREGISTREMENT**, avec compteur REC.
  - **DIFFUSER EN DIRECT** vers YouTube, Facebook ou un serveur privé, configurés dans le projet.
- Le bouton **SIMPLE / PRO** en haut fait passer d'un mode à l'autre sans rien perdre.

---

## 4. La Régie PRO — pour les réalisateurs

L'écran est organisé comme une vraie régie de télévision.

**Barre du haut :** nom du projet, SIMPLE/PRO, horloge, **REC** avec durée, **LIVE 3/3** (destinations actives), CPU, GPU, images perdues, alertes.

**Scènes (colonne de gauche).** Chaque scène est une composition (caméra seule, PiP, côte à côte…) avec un raccourci F5 à F12. Exemple : Accueil, Prédication, Chorale, Double caméra, Présentation, Annonces, Pause, Générique fin. Le bouton **+ Scène** en crée une.

**PREVIEW (vert) et PROGRAM (rouge).** On prépare le plan suivant dans PREVIEW pendant que PROGRAM est à l'antenne.

**Transitions :**
- **CUT** (coupe sèche) et **AUTO** (transition automatique).
- **T-BAR** pour une transition manuelle à la souris.
- **Types :** CUT, FADE, WIPE, SLIDE, ZOOM, STINGER (animation vidéo).
- **Durée** réglable, par exemple 0,8 s.
- **FTB**, le fondu au noir.

**Multiview.** Toutes les sources en vignettes avec leurs infos (résolution, débit, batterie). **Clic = PREVIEW, double-clic = CUT.** Les étiquettes PGM et PVW sont sur les vignettes. Le bouton **+ Source** en ajoute.

**Panneau de droite** avec quatre onglets :
- **Couches** : liste des couches de la scène, du haut vers le bas, par exemple logo global, lower third, CAM 02 en PiP, CAM 04 plein cadre.
- **Titres** : propriétés du titre sélectionné (position X/Y, taille, nom, fonction, animation d'entrée, durée d'affichage).
- **Médias.**
- **Replay.**

**Audio (bas de l'écran).** Une tranche par source (CAM 01, CAM 02, CONSOLE, VIDÉO 1, MUSIQUE…) avec vumètre, fader, M (muet) et S (solo). Le **MASTER** est en LUFS, avec les boutons **AFV** et **PFL casque**.

**Macros.** Des boutons INTRODUCTION F1, PAUSE PUB F2, PRÉDICATION F3, FIN F12… Le bouton **+** en ajoute.

**Intercom.** « Parler à TOUS (maintenir) », parler à une caméra précise, consignes écrites.

---

## 5. Éditeur de scène et couches

- On édite la scène **dans PREVIEW** sans toucher à l'antenne, puis on clique sur **« Envoyer en PVW »**.
- **Outils :** sélection, texte, image, forme, caméra, horloge. On peut aussi aligner les éléments, les aimanter (magnétisme) et afficher les zones sûres.
- **Couches globales** (présentes sur toutes les scènes : logo, horloge) et **couches de la scène** (titre, caméra en PiP, cadre arrondi, caméra plein cadre, fond de couleur).
- **Transformation :**
  - position, taille, rotation, opacité ;
  - **rognage** haut, bas, gauche, droite.
- **Correction colorimétrique :**
  - luminosité, contraste, saturation, température ;
  - LUT 3D en option.
- **Chroma key** (fond vert ou bleu, pipette).
- **Animation** d'entrée et de sortie : glisser, fondu…
- **Dispositions multicaméras en un clic :** Picture-in-Picture, Côte à côte, Trois caméras, Quatre caméras, Orateur + présentation, Mosaïque, Personnalisée.
- Les boutons **Annuler** et **Enregistrer comme modèle** complètent l'éditeur.

---

## 6. Titres et habillage

- **Bibliothèque de modèles animés :**
  - Lower third (nom + fonction), Breaking News, Texte défilant ;
  - Score sportif, Chrono / heure, Compte à rebours ;
  - Générique d'ouverture, Générique fin ;
  - Filigrane, Logo de chaîne.
- **Style :**
  - police, taille du nom et de la fonction ;
  - couleur du bandeau, transparence, bordure, ombre ;
  - position (bas gauche…), animation (volet gauche…) ;
  - durée, par exemple « 8 s puis sortie ».
- **Aperçu avec lecture de l'animation** (entrée 0,6 s, tenue 8 s, sortie 0,4 s).
- **Données rapides** : même design, texte différent. On prépare la liste des intervenants (Pasteur Jean Mabiala, Frère Daniel Nsimba, Sœur Grâce Lukeba, Chorale Bondeko…), puis chaque ligne s'envoie d'un clic en **PVW** ou à l'**Antenne**. La liste peut aussi être importée depuis un fichier **CSV**.
- **Import et export de modèles** (`.zutitle`).

---

## 7. Mélangeur audio

- **Deux modes :**
  - **Console fixe** : le son vient de la table de mixage, et changer de caméra ne change pas le son.
  - **Audio Follow Video (AFV)** : le son suit la caméra à l'antenne.
- **Entrées :**
  - le micro de chaque caméra ;
  - la console (carte son USB), un micro de régie, les vidéos, la musique (playlist), le son du PC.
- **Réglages par entrée :** vumètre, fader, muet, solo.
- **Détail d'un canal :**
  - gain, **décalage A/V** (pour resynchroniser le son), panoramique ;
  - passe-haut 80 Hz, noise gate, débruitage ;
  - **égaliseur 4 bandes** et **compresseur** (seuil, ratio, attaque, relâchement, réduction affichée).
- **Routage :** vers PROGRAM, ISO et casque.
- **Bus de sortie :**
  - **PROGRAM** (antenne + enregistrement, avec limiteur à −1 dBTP) ;
  - **CASQUE** (écoute PFL) ;
  - **ISO** (pistes séparées).
- **Mesure de sonie** M / S / I en LUFS (norme de diffusion à −14 LUFS).
- **Intercom isolé :** il n'est **jamais** routable vers PROGRAM, ce qui est garanti par le logiciel. Le micro régie parle aux cadreurs, et les cadreurs répondent au casque régie en appuyant pour parler.

---

## 8. Sources et appairage des caméras

- **Types de sources :**
  - caméras Zu (Android), webcam USB, carte d'acquisition HDMI ;
  - caméra IP (RTSP), flux RTMP entrant, flux SRT ;
  - capture d'écran ou de fenêtre, présentation, image, vidéo ;
  - fichier audio ou micro, couleur unie ou texte ;
  - plus tard : page Web, NDI.
- **Connecter une caméra :**
  - scanner le **QR code** (à usage unique, renouvelé toutes les 5 min) ;
  - ou choisir la régie dans la liste ;
  - ou taper le **code à 6 chiffres**.
- **Demande de connexion :** la régie affiche le modèle du téléphone, son adresse, sa clé d'appareil, ses capacités (1080p60, H.264/HEVC…) et la qualité du Wi-Fi. On lui donne un nom (« CAM 06 · BALCON »), puis on **l'accepte comme Cadreur** ou on le **refuse**.
- **Tableau des caméras :** nom, appareil, flux (main 1080p30 + proxy 360p), réseau (RTT, pertes), batterie et état (PGM, PVW, Disponible, ALERTE, Reconnexion…). Les boutons **Régler** et **Révoquer** sont sur chaque ligne.
- **Réglages par caméra :**
  - résolution, images/s, codec, débit plafond ;
  - adaptation automatique du débit, flux principal toujours actif, verrouillage de la qualité à l'antenne.
- **Si une caméra à l'antenne est perdue :** Zu gèle la dernière image pendant 500 ms, puis bascule automatiquement vers une caméra de secours (par exemple CAM 03 · LARGE).

---

## 9. Diffusion et enregistrement

- **Direct simultané vers plusieurs destinations :** YouTube, Facebook, serveur privé (RTMP/RTMPS ou SRT). Chaque destination a son état (EN DIRECT, RECONNEXION…), son débit, ses images perdues et ses boutons **Forcer** et **Arrêter**.
- **Un seul profil partagé**, par exemple 1080p30 H.264 6 Mb/s, GOP 2 s, AAC 160 kb/s. Zu vérifie le débit montant disponible avant de démarrer.
- **Reconnexion automatique :** une destination qui tombe ne coupe ni les autres ni l'enregistrement.
- **Bouton « ARRÊTER TOUT LE DIRECT »** avec confirmation.
- **Enregistrement local :**
  - **PROGRAM** : MP4 fragmenté, par segments de 30 min ;
  - **ISO** : chaque caméra copiée sans réencodage en MKV, pour remonter après ;
  - **CLEAN FEED** : l'image sans logo ni titres.
- **Nommage automatique** `{projet}_{date-heure}_{PGM|ISO-CAMxx|CLEAN}_{segment}`, avec l'espace disque et la durée restante affichés.
- **Un fichier interrompu reste lisible** jusqu'au dernier fragment. Un historique liste les enregistrements (complet, récupéré après coupure).
- **2e écran et moniteurs :**
  - sortie plein écran PROGRAM sur un projecteur ou une TV ;
  - flux moniteur 720p pour les autres écrans de la salle.

---

## 10. Supervision et calibration

- **Alertes en clair**, par exemple « CAM 04 : batterie 12 %, température élevée, débit réduit » avec un bouton **Envoyer consigne**, ou « Facebook : reconnexion en cours ».
- **Tableau de toutes les sources :** résolution, images/s réelles, débit, latence, pertes, Wi-Fi, niveau audio, batterie, température, enregistrement local, état.
- **Santé de la régie :**
  - CPU, GPU, mémoire, encodeur, décodeurs actifs ;
  - images perdues, débit entrant et sortant ;
  - retard commun, durées direct et REC.
- **Courbe de latence par caméra** sur les 10 dernières minutes.
- **Calibration A/V (glass-to-glass) :** on filme l'horloge affichée et Zu mesure la latence réelle et le décalage son/image.
- **Journal des événements** (coupes, titres, pertes, reconnexions, avec qui a fait quoi), exportable.

---

## 11. Médias et playlists

- **Bibliothèque :** vidéos (MP4, MKV, MOV), audio (MP3…), images (PNG, JPG), avec filtres Tout, Vidéos, Audio, Images.
- **Lecteur** avec aperçu en PVW, barre de temps, temps restant et boutons précédent, recul, lecture, avance, suivant. Le bouton **« Lancer à l'antenne »** passe le média en PROGRAM.
- **Playlists**, par exemple « Avant le culte » : on y glisse les médias, avec lecture automatique de l'élément suivant, lecture en boucle et ordre aléatoire.
- **À la fin de la playlist**, une action est programmée, par exemple « Transition AUTO vers CAM 01 · PODIUM ».
- **Son du média** sur son propre canal du mélangeur (VIDÉO 1).
- **Stingers** (vidéos de transition avec transparence).

---

## 12. Instant Replay

- **Mémoire tampon de 30 s par caméra** en RAM (flux compressés, environ 38 Mo par caméra).
- **Replay instantané** à −5 s, −10 s, −15 s ou −30 s.
- **Point d'entrée [I] et de sortie [O]** sur la barre de temps.
- **Ralenti** à 100 %, 75 %, 50 % ou 25 % (fluide si la caméra filme en 50/60 i/s).
- **DIFFUSER LE REPLAY** et **RETOUR AU DIRECT**, avec habillage « REPLAY » et stinger à l'entrée et à la sortie.
- **Touche M** pour marquer un moment, qui apparaît en repère orange sur les tampons.
- **Clips enregistrés** (« But 1-0 · CAM 03 »…), copiés sans réencodage et ajoutés à la bibliothèque Médias.

---

## 13. Macros et raccourcis

- **Une macro enchaîne plusieurs actions en une seule touche.** Exemple « INTRODUCTION » (F1) :
  1. Scène « Accueil » en PROGRAM ;
  2. lancer le générique ;
  3. baisser la musique de −6 dB en 2 s ;
  4. activer le logo ;
  5. démarrer l'enregistrement ;
  6. démarrer le direct ;
  7. attendre la fin du générique ;
  8. AUTO vers CAM 01.
- **Actions possibles :**
  - scène, CUT/AUTO, couche on/off, titre, média ;
  - audio (volume, muet, fondu) ;
  - REC, LIVE (destination par destination) ;
  - attente (durée ou fin de média), commande caméra, message intercom.
- **Déclencheurs :** clavier (F1…), **MIDI**, télécommande, **Companion / Stream Deck**, heure programmée (« dim. 09:28 »).
- **Raccourcis de la régie :**

  | Touche | Action |
  |---|---|
  | 1–9 | source en PREVIEW |
  | Ctrl + 1–9 | CUT direct |
  | Espace | CUT |
  | Entrée | AUTO |
  | B | fondu au noir |
  | Ctrl + R | démarrer / arrêter REC |
  | Ctrl + L | direct (avec confirmation) |
  | M | marquer un moment (replay) |
  | T (maintenu) | parler à tous (intercom) |

---

## 14. Réglages, appareils et rôles

- **Quatre rôles avec permissions :** Réalisateur, Assistant, Cadreur, Observateur. Chaque commande reçue est vérifiée par la régie selon le rôle de l'appareil qui l'envoie.

  | Permission | Réalisateur | Assistant | Cadreur | Observateur |
  |---|---|---|---|---|
  | Voir PROGRAM / Multiview | Oui | Oui | Limité | Oui |
  | Changer de caméra, CUT / AUTO | Oui | Oui | — | — |
  | Titres, logos, couches | Oui | Oui | — | — |
  | Lancer des médias | Oui | Oui | — | — |
  | Audio (mute, volumes) | Oui | Limité | — | — |
  | Démarrer / arrêter REC | Oui | — | — | — |
  | Démarrer / arrêter le direct | Oui | — | — | — |
  | Piloter les caméras distantes | Oui | Limité | — | — |
  | Intercom : parler | Oui | Oui | Oui | — |
  | Gérer appareils et réglages | Oui | — | — | — |

- **Appareils autorisés,** chacun identifié par une clé, avec révocation en un clic.
- **Sécurité :**
  - clés de diffusion chiffrées par Windows (DPAPI), jamais affichées ni écrites dans les journaux ;
  - code d'accès obligatoire et acceptation manuelle des nouveaux appareils.
- **Performances :**
  - cadence du Multiview adaptative, résolution des proxys ;
  - ordre des encodeurs (NVENC → QSV → AMF → Media Foundation) ;
  - « ne jamais dégrader PROGRAM sans confirmation ».
- **Réseau :** interface, ports (TCP 7400 contrôle, UDP 7401 médias SRT), latence SRT, état du pare-feu.
- **Autres rubriques :** enregistrement, contrôleurs (MIDI, Companion), langue et interface, journal et diagnostic, à propos et licences.

---

## 15. Mode MONITOR (autre PC ou écran)

- **Affiche le PROGRAM d'une régie** (ou PREVIEW, Multiview, une caméra précise), par exemple pour la salle, le pupitre ou la sacristie.
- **Informations autour de l'image :**
  - **vumètre audio** du programme (LUFS, crête) et le **prochain plan (PVW)** ;
  - le **conducteur** (Louange terminé, Prédication 12:40 restant, Chorale, Annonces) ;
  - les **messages de la régie** (« Chorale dans 2 minutes, prévenir le chef de chœur »).
- **Rôle Observateur :** il regarde mais ne commande rien.

---

## 16. Mode TÉLÉCOMMANDE (autre PC ou tablette)

- **Piloter la régie à distance** selon son rôle, par exemple un Assistant :
  - PREVIEW / PROGRAM, gros boutons **CUT** et **AUTO** ;
  - sources → PREVIEW ;
  - titres (Pasteur J. Mabiala À L'ANTENNE, Frère D. Nsimba…), logo ;
  - médias et audio (générique, reportage, console, musique muette) ;
  - **caméra distante** (zoom, exposition, plan serré, plan large) ;
  - **MAINTENIR POUR PARLER** (intercom vers tous les cadreurs).
- **Ce qui est réservé au Réalisateur** (REC, DIRECT) apparaît grisé.

---

## 17. Zu Camera (Android)

- **Transforme un téléphone en caméra de régie :** 1080p30 H.264 + proxy 360p, son AAC.
- **Connexion :** découverte automatique de la régie, QR code ou code à 6 chiffres.
- **Tally :** bordure **rouge « ● ANTENNE »** quand le téléphone est diffusé, **verte « ● PRÊT »** quand il est en PREVIEW.
- **À l'écran :** batterie, débit, latence (RTT).
- **Rotation automatique :** l'image est toujours droite.
- **Fiabilité :**
  - reconnexion automatique ;
  - adaptation du débit si le Wi-Fi faiblit ;
  - enregistrement local de secours en option.
- **Commandes de la régie :** zoom, exposition, consignes, intercom.

---

## 18. Ce dont on a besoin

- **Régie :** un PC Windows 10 ou 11 avec une carte graphique récente (Intel UHD 620 minimum ; NVIDIA, AMD ou Intel Arc conseillés pour 4 caméras et plus).
- **Caméras :** des téléphones Android 8 ou plus récents.
- **Réseau :** un routeur Wi-Fi dédié, idéalement en **5 GHz** ou Wi-Fi 6, avec la régie branchée en câble Ethernet.
- **Direct :** une connexion Internet avec au moins 2 × le débit du direct en montant.

---

## 19. Où on en est

| Fonction | État |
|---|---|
| Caméras Android → régie (SRT, 1080p30 + proxy, son) | ✅ fait (v0.1) |
| Découverte automatique, tally rouge/vert, rotation automatique | ✅ fait (v0.2) |
| Régie Simple : sources, fondu 0,5 s, logo, titre, REC | ✅ fait |
| Régie Pro : PREVIEW/PROGRAM, CUT, AUTO, T-BAR | ✅ fait |
| Médias (vidéos en boucle, images), glisser-déposer | ✅ fait |
| Écoute du son, AFV, son dans l'enregistrement | ✅ fait |
| Interface fidèle aux maquettes : Accueil & projets (01), Régie PRO (02), SIMPLE (03) | ✅ v0.3.1 |
| Projets, modèles de production, reprise après coupure, capacités détectées | ✅ v0.3.1 |
| Sources & appairage (07) : code à 6 chiffres, QR, demande de connexion, nom, réglages poussés au téléphone, secours si perte à l'antenne | ✅ v0.3.2 · Zu Camera 0.3.0 |
| Sorties & diffusion (08) : direct RTMP / RTMPS (YouTube, Facebook) et SRT, une seule compression partagée, reconnexion automatique par destination, clés chiffrées (DPAPI), enregistrement PROGRAM + ISO par caméra, historique | ✅ v0.3.3 |
| Mélangeur audio (06) : toutes les caméras + micro du PC + son du PC, faders, M/S (PFL), gain, passe-haut, gate, égaliseur 4 bandes, compresseur, panoramique, décalage A/V, routage, Console fixe / AFV, limiteur, LUFS M/S/I, AAC stéréo vers enregistrement et direct | ✅ v0.3.4 |
| Médias & playlists (10) : bibliothèque vidéos / sons / images avec vignettes animées, lecteur (lecture, pause, ±10 s, barre de position), « Lancer à l'antenne », playlist du projet (ordre, enchaînement automatique, boucle, transition AUTO vers une caméra à la fin), son des vidéos et des MP3 dans le mélangeur (suit l'image ou indépendant), médias gardés dans le projet | ✅ v0.3.5 |
| Titres & habillage (05) : 6 modèles (lower third, breaking news, texte défilant, heure, compte à rebours, générique), taille nom / fonction, 5 couleurs, opacité du fond, position, animation (volet, fondu, coupe), durée, aperçu animé sur PVW, données rapides PVW / Antenne, import CSV, export / import de modèle .zutitle | ✅ v0.3.6 |
| Macros & raccourcis (12) : macros du projet modifiables (jusqu'à 12, 12 actions chacune) : CUT, AUTO, média, fondu audio, logo, titre, REC, direct, attente (durée ou fin du média), noir ; touches F1–F4 / F12, barre MACROS, exécution pas à pas visible, arrêt par Échap, liste des raccourcis | ✅ v0.3.7 |
| Instant Replay (11) : tampon de 30 s par caméra en mémoire (flux compressé, sans réencodage), boutons -5 / -10 / -15 / -30 s, ralenti 100 / 75 / 50 / 25 %, points d'entrée / sortie (I / O, ou glisser sur la frise), repères (touche M, aussi depuis la régie) avec extrait de 6 s autour, « Diffuser le replay » avec transition et habillage REPLAY, retour au direct automatique, clips enregistrés en .ts et ajoutés aux Médias | ✅ v0.3.8 |
| Réglages, appareils & rôles (13) : réglages de la machine (tous les projets) depuis l'accueil (⚙) ou la régie ; matrice rôles × permissions modifiable (Réalisateur, Assistant, Cadreur, Observateur) ; appareils autorisés avec rôle, clé, état (connecté / vu à…), révocation ; admission : code d'accès obligatoire ou acceptation automatique ; débit PROGRAM, latence SRT, dossier des enregistrements ; état du réseau et du pare-feu ; journal en direct ; à propos & licences | ✅ v0.3.9 |
| Supervision & calibration (09) : alertes (batterie, Wi-Fi, cadence, retard, direct en reconnexion), tableau des caméras (résolution, i/s réel, débit, RTT, retard, pertes, Wi-Fi, audio, batterie, ISO, état), tuiles régie (CPU, mémoire GPU, mémoire, encodeur, décodeurs, images perdues, débits entrant / sortant, latence SRT, durées direct / REC), courbe du retard sur 10 min, calibration glass-to-glass automatique par flash + bip (latence et décalage A/V, appliqué au mélangeur), journal des événements exportable | ✅ v0.3.10 |
| Éditeur de scène & couches (04) : scènes composées de plusieurs caméras / médias sur un fond, utilisables comme une source (PVW, PGM, scènes F5-F11) ; glisser, poignées, magnétisme, zones sûres, position / taille / opacité / rognage au clavier, « remplir le cadre », 6 dispositions (PiP, côte à côte, 3, 4, orateur + présentation, mosaïque), annuler, son de la couche du fond | ✅ v0.3.11 |
| Écrans distants : Monitor (14) et Télécommande (15) dans un navigateur (téléphone, tablette, PC) via http://<régie>:7480 — code par rôle (Observateur / Assistant), QR code, PROGRAM / PREVIEW / Multiview / caméras en direct, son PGM (LUFS), titres, logo, sources, médias, mute, fondu au noir, REC / direct selon la matrice des permissions, message de la régie | ✅ v0.3.12 |
| Intercom navigateur : « Maintenir pour parler » sur les écrans distants (micro du téléphone → casque de la régie et autres écrans), « Parler à TOUS » / F9 sur la régie → écrans distants, nom de chaque intervenant, matrice « Intercom : parler », bus isolé (jamais dans PROGRAM) ; page aussi en HTTPS (certificat auto-signé de la régie) pour autoriser le micro | ✅ v0.3.13 |
| Intercom des cadreurs : Zu Camera 0.3.1 avec « 🎧 Écoute » et « 🎙 PARLER » (maintenir), voix sur la liaison SRT existante, son de la caméra coupé dans PROGRAM pendant qu'on parle ; la régie, les écrans distants et les autres cadreurs s'entendent tous (chacun sauf soi-même) | ✅ v0.3.14 |
| Zu plus simple : barre d'insertion (Caméra, Vidéo, Image, Musique, Titre, Plein écran) avec un filtre de fichier par type ; panneau « Réglages » du média (lecture, boucle, volume, antenne, retirer) ; sorties plein écran PROGRAM et Multiview sur un 2e écran ou sur celui-ci, F11 pour la régie ; nouvelle palette | ✅ v0.3.15 |
| Scènes, couches, PiP, éditeur | à faire |
| Titres animés, données rapides | à faire |
| Sources, QR, appairage, rôles | à faire |
| Supervision, calibration | à faire |
| Playlists, Instant Replay, macros, MIDI | à faire |
| Monitor, Télécommande, intercom | à faire |

*Zu — GLIS VISION*
