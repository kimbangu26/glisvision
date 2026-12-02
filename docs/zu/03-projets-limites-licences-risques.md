# 03 — Projets et configurations, limites techniques, dépendances et licences, risques

Couvre les points 11 à 14 du cahier des charges.

---

## 11. Gestion des projets et configurations

### 11.1 Format **[DÉCISION PROPOSÉE]**

Un projet est un **dossier** `NomDuProjet.zuproj/`. À l'export, il devient une archive `.zupack` (ZIP).

```
Culte-dimanche.zuproj/
  project.json          ← état complet sérialisé, "schema": 1, sans aucun secret
  devices.json          ← appareils connus : id, nom, rôle, empreinte de clé publique (jamais de clé privée)
  media/                ← logos, images, vidéos, stingers, polices (copiés ou référencés)
  templates/            ← modèles de titres et de scènes propres au projet
  thumbs/               ← miniatures (régénérables)
  autosave/
    state-<rev>.json    ← instantanés atomiques (écriture dans un fichier temporaire, fsync, puis renommage)
    journal.log         ← commandes depuis le dernier instantané, pour rejouer après un crash
```

- **Secrets** : les destinations référencent une entrée du coffre (`"keyRef": "vault:dest/3f2a…"`), jamais la clé elle-même. À l'export, l'option « Inclure les clés » est **désactivée par défaut** ; si elle est activée, les clés sont chiffrées par une phrase de passe saisie à l'export.
- **Versionnement du schéma** : chaque version du format a une **migration** testée (`v1 → v2`). Un projet plus récent que l'application est ouvert **en lecture seule**, avec un avertissement.
- **Médias** : ils sont référencés par une empreinte (hash) et un chemin relatif. Si un fichier manque, il est signalé à l'ouverture, avec une option « Rechercher le fichier ».

### 11.2 Sauvegarde et récupération

- **Sauvegarde automatique** : instantané toutes les 30 s si l'état a changé, et à chaque action structurante (création ou suppression de scène, de source, de sortie). Le journal des commandes est écrit en continu.
- **Récupération après crash** : au lancement, si `autosave/` est plus récent que la dernière sauvegarde explicite, Zu propose « Reprendre la production interrompue ». Il rejoue alors le journal et rouvre les sessions caméras. Les caméras ayant conservé leur clé se reconnectent automatiquement.
- **Enregistrements interrompus** : un scan des fichiers `*.part` est lancé ; le MP4 fragmenté reste lisible jusqu'au dernier fragment ; le fichier est finalisé et ajouté à l'historique.

### 11.3 Modèles de projets fournis

Culte · Journal télévisé · Conférence · Mariage · Concert · Match de football · Interview · Émission en studio.

Chaque modèle préconfigure : les scènes, les couches globales (logo), les titres, les macros, les profils d'enregistrement et de diffusion, et le mode audio (AFV ou console fixe).

### 11.4 Place de BIOX, d'Alice Data Base et de xGO

- Zu est une **application native temps réel**. Ses données locales sont des fichiers de projet ; **elles ne nécessitent aucun moteur de base de données**, et je ne recommande ni MySQL, ni SQLite, ni ADB *dans* l'application.
- Les points d'intégration naturels avec l'écosystème sont des **services optionnels** :
  - synchronisation et sauvegarde des projets dans un compte xGO ;
  - relais multistream hébergé par xGO LIVE NEXT ;
  - publication des enregistrements vers xGO LIVE NEXT ;
  - licences et activation.
- Ces intégrations passent par une API réseau à définir **à partir des spécifications réelles** de BIOX et de xGO LIVE NEXT, que je n'ai pas. **Je ne conçois aucune de ces intégrations avant d'avoir lu leurs documents de référence.**

---

## 12. Limites techniques prévisibles

| # | Limite | Conséquence | Réponse prévue |
|---|---|---|---|
| L-1 | **Capacité Wi-Fi partagée** : tous les clients se partagent le temps d'antenne du canal | Le nombre de caméras en 1080p est borné par le réseau avant de l'être par la régie | Proxys légers, suspension du flux main, régie en Ethernet, assistant réseau, budget affiché en direct |
| L-2 | **Point d'accès mobile d'un téléphone** : nombre de clients limité (souvent ~5 à 10 selon le modèle **[À VÉRIFIER]**), puissance faible, échauffement | Valable pour 2 à 3 caméras, pas plus | Supporté, avec un avertissement clair. Recommandation : un routeur Wi-Fi 6 dédié |
| L-3 | **Isolation des clients** sur certains routeurs et Wi-Fi d'hôtel ou d'entreprise | Découverte et flux impossibles | Diagnostic automatique (« les appareils ne peuvent pas se joindre ») et procédure de résolution |
| L-4 | **Instances de décodeurs matériels sur Android** (souvent 4 à 16 selon le SoC) | Plafond dur du nombre de sources décodées sur une régie Android | Plan de décodage + flux proxy ; au-delà, les vignettes sont gelées |
| L-5 | **Encodeurs simultanés sur la caméra** (main + proxy + enregistrement local) | Certains téléphones refusent 2 ou 3 encodeurs, surtout en 4K | Essai réel au premier lancement ; l'enregistrement local peut réutiliser le flux main |
| L-6 | **Contrôles manuels Camera2** réels seulement sur les appareils FULL/LEVEL_3 ; objectifs physiques pas toujours exposés aux applications tierces | Contrôles incomplets sur une partie du parc | Affichage strict des capacités ; liste de compatibilité publiée |
| L-7 | **Thermique** : un téléphone qui encode en 1080p avec l'écran allumé et le Wi-Fi actif chauffe en 30 à 60 min **[À MESURER]** | Baisse de cadence ou arrêt forcé par l'OS | Écran assombri, débit adaptatif, alerte précoce ; conseils : retirer la coque, ventilation, éviter le soleil |
| L-8 | **4K multicaméra en direct par Wi-Fi** | Non réaliste au-delà de 1 à 2 caméras | 4K en enregistrement local, 1080p transmis |
| L-9 | **HEVC** : décodage et encodage inégaux selon les appareils ; HEVC sur RTMP seulement via le RTMP étendu, et pas sur toutes les plateformes | | H.264 par défaut partout ; HEVC en option négociée |
| L-10 | **Sessions NVENC** limitées sur les GPU NVIDIA grand public **[À VÉRIFIER]** | ISO + PGM + CLEAN + moniteurs peuvent dépasser la limite | Les ISO se font par remultiplexage (aucun encodage) ; le Budget Manager compte les sessions |
| L-11 | **Source page Web** : nécessite un moteur de navigateur rendu hors écran (WebView2/CEF sous Windows ; Android plus limité) | Coût élevé, sécurité à surveiller | Phase 6 ou ultérieure ; sous Windows d'abord |
| L-12 | **Capture de fenêtre** : impossible sur Android (capture d'écran entier via MediaProjection uniquement) | | Windows uniquement |
| L-13 | **Webcams USB sur Android** : prise en charge UVC native absente sur beaucoup de téléphones | | Prise en charge via la classe UVC dans l'application (libuvc) en Phase 6 ; liste de compatibilité |
| L-14 | **Restrictions Android** en arrière-plan, sur l'usage de la caméra et sur l'optimisation de batterie, différentes selon les constructeurs | Mise en pause de la caméra par l'OS | Service de premier plan, guide d'exclusion par constructeur, détection et alerte |
| L-15 | **Latence plancher** : capture + encodage + réseau + tampon SRT + décodage + composition + affichage | Une latence de quelques images est incompressible | Objectif < 150 ms en LAN propre **[À MESURER]** ; aucune promesse avant la Phase 1 |
| L-16 | **Alpha sur décodeurs matériels** quasi inexistant | Stingers avec transparence | Format packed alpha (§6.2 du fichier 01) |
| L-17 | **Un téléphone utilisé comme régie** | Écran et budget thermique limités | Mode Simple, 2 à 4 caméras **[À MESURER]** |

---

## 13. Dépendances et licences

| Dépendance | Usage | Licence | Points d'attention |
|---|---|---|---|
| libsrt | Transport | MPL-2.0 | Modifications des fichiers SRT à publier ; liaison libre |
| FFmpeg (libavformat, libavcodec partiel, libavutil, libswresample) | Multiplexage, RTMP(S), lecture de médias, entrées externes | **LGPL-2.1+** si compilé **sans** `--enable-gpl` / `--enable-nonfree` | Liaison dynamique ; fournir les sources de la version utilisée, permettre le remplacement de la bibliothèque, mentions légales |
| OpenSSL 3 (ou mbedTLS) | TLS du contrôle, RTMPS | Apache-2.0 | — |
| libopus | Audio du transport et de l'intercom | BSD-3 | Sans redevance |
| RNNoise | Débruitage | BSD-3 | — |
| speexdsp (rééchantillonneur) ou libsamplerate | Rééchantillonnage asynchrone | BSD | — |
| Oboe | Audio Android | Apache-2.0 | — |
| ThorVG | Vectoriel, Lottie | MIT | Validation en spike |
| FreeType | Polices | FTL (choisie plutôt que GPLv2) | Mention de crédit |
| HarfBuzz | Mise en forme du texte | MIT (« Old MIT ») | — |
| zxing-cpp | QR code | Apache-2.0 | — |
| Flutter / Dart | Interface | BSD-3 | — |
| nlohmann/json ou simdjson | JSON | MIT / Apache-2.0 | — |
| GoogleTest | Tests | BSD-3 | Développement seulement |
| openh264 (option de repli) | Encodage H.264 logiciel | BSD-2 | La couverture des brevets par Cisco ne s'applique qu'au binaire téléchargé chez Cisco **[À VÉRIFIER]** |
| libuvc (Phase 6) | Webcams USB sur Android | BSD | — |
| Qt 6 (repli uniquement) | Interface | LGPLv3 / GPL / commerciale | Obligations LGPL sur Android (possibilité de reliaison) ; licence commerciale coûteuse |
| NDI SDK (futur) | Interopérabilité | Propriétaire | Conditions de marque et de distribution **[À VÉRIFIER]** |
| ASIO SDK (Windows, option) | Cartes son professionnelles | Propriétaire Steinberg, une option GPLv3 aurait été annoncée **[À VÉRIFIER]** | Ne pas intégrer avant vérification |

**Brevets des codecs** :
- H.264, HEVC et AAC sont couverts par des pools de brevets. En utilisant **les codecs matériels de la plateforme** (MediaCodec, Media Foundation), les licences sont en général portées par le constructeur de l'appareil ou par l'éditeur de l'OS. Ce n'est pas vrai d'un codec logiciel embarqué.
- **[À VÉRIFIER avec un juriste avant la distribution commerciale.]** Je ne suis pas en mesure de donner un avis juridique.

**Exclus** : x264 et x265 (GPL), composants FFmpeg `nonfree` (fdk-aac), et toute dépendance GPL liée au binaire.

Un fichier `THIRD_PARTY_NOTICES` et un inventaire SBOM (CycloneDX) seront générés automatiquement par la CI.

---

## 14. Risques techniques et parades

| # | Risque | Prob. | Impact | Parade | Moment de la preuve |
|---|---|---|---|---|---|
| R-1 | Interopérabilité des textures Flutter ↔ D3D11/GLES insuffisante (latence, copies cachées) | Moyenne | Fort | Spike P0-4 ; repli Qt Quick ; la sortie plein écran est déjà native | Phase 0 |
| R-2 | Gigue Wi-Fi (économie d'énergie, interférences) qui dépasse la fenêtre SRT | Forte | Fort | Verrou Wi-Fi faible latence, 5 GHz, ABR, latence SRT ajustable, alertes, assistant réseau | Phase 1 |
| R-3 | Disparités Camera2/MediaCodec selon les constructeurs | Forte | Moyen | Matrice de 10 à 15 appareils de test (dont entrée de gamme vendue en RDC), liste de quirks, essais réels de capacités | Phases 1 à 8 |
| R-4 | Dérive d'horloge ou horodatages caméra peu fiables (`UNKNOWN`) | Moyenne | Fort | Synchronisation type NTP + régression ; détection ; rééchantillonnage asynchrone ; décalage manuel | Phase 2/4 |
| R-5 | Surchauffe des caméras lors de longues sessions | Forte | Fort | Gestion thermique active, recommandations matérielles, tests de 4 h | Phase 1, puis 8 |
| R-6 | Fuite mémoire ou de ressources GPU au cours de sessions de plusieurs heures | Moyenne | Critique | Sanitizers en CI, compteurs de ressources, test d'endurance automatisé de 8 h à chaque version | Dès la Phase 2 |
| R-7 | Panne d'une destination qui bloque l'encodeur partagé | Moyenne | Critique | Files bornées par sortie, politique de rejet, fil séparé ; test d'injection de panne | Phase 5 |
| R-8 | Dispersion de l'équipe (périmètre énorme) | Forte | Fort | Portes de phase strictes, aucun chantier ouvert sur la phase N+2 | Permanent |
| R-9 | Dépendance aux connaissances d'une personne | Forte | Fort | ADR, documentation des moteurs, tests ; revue de code systématique | Permanent |
| R-10 | Fuite de clés de diffusion | Faible | Fort | Coffre de l'OS, type `Secret<T>` non journalisable, tests de rédaction des journaux | Phase 5 |
| R-11 | Modification par les plateformes de diffusion (RTMPS, codecs, limites) | Moyenne | Moyen | Modules de destination configurables ; SRT et RTMP générique toujours disponibles | Permanent |
| R-12 | Commandes concurrentes depuis plusieurs télécommandes | Moyenne | Moyen | Révisions, idempotence, verrou de transition, rôles | Phase 6 |
| R-13 | Le choix de GLES limite les effets avancés à terme | Faible | Moyen | `IGpuDevice` permet d'ajouter un backend Vulkan sans toucher aux moteurs | Phase 7+ |

### R-continuité — Stratégie en cas de perte d'une caméra à l'antenne

Elle est configurable par projet, et éventuellement par scène :

1. **Geler la dernière image** pendant `T1` ms (par défaut 500 ms). Pendant ce délai, l'audio de la caméra est coupé en fondu.
2. Puis exécuter l'une des actions suivantes :
   - **basculer vers la caméra de secours** désignée, par un CUT ou un fondu court ;
   - **ou afficher l'image d'attente** du projet ;
   - **ou basculer vers la scène de secours**.
3. Au retour de la caméra : **pas de retour automatique à l'antenne** par défaut ; un indicateur « CAM 02 de retour » s'affiche. Le retour automatique reste disponible en option.
4. Toute bascule automatique est journalisée et notifiée (bandeau orange dans la régie et vibration sur la télécommande).
