# Zu — Régie vidéo multicaméra professionnelle

**Dossier de conception v0.1 — 2 décembre 2026**
Statut : **EN CONCEPTION. Aucun code ne sera écrit avant un ordre explicite.**

---

## 0. Conventions de ce dossier

Chaque affirmation importante porte l'un de ces marqueurs :

| Marqueur | Signification |
|---|---|
| **[DÉCISION PROPOSÉE]** | Mon choix argumenté. Il devient une décision seulement après ta validation. |
| **[HYPOTHÈSE]** | Raisonnable, mais pas encore prouvée sur ce projet. |
| **[À MESURER]** | Valeur cible. Elle ne compte pas comme une promesse avant la mesure (Phase 0/1). |
| **[À VÉRIFIER]** | Fait externe (licence, limite d'un pilote, politique d'une plateforme) à recontrôler avant d'en dépendre. |

Aucune performance de ce dossier n'a été mesurée. Les chiffres sont des **budgets de conception** et des **objectifs**.

## 1. Sommaire

| Fichier | Contenu | Points du cahier des charges |
|---|---|---|
| [README.md](README.md) | Synthèse, décisions clés, arbitrages demandés | — |
| [01-architecture.md](01-architecture.md) | Architecture, technologies, protocole, communication, synchro A/V, GPU, performances, moteurs | 1 à 8 |
| [02-interfaces.md](02-interfaces.md) | Structure des menus, maquettes des interfaces | 9, 10 |
| [03-projets-limites-licences-risques.md](03-projets-limites-licences-risques.md) | Projets et configurations, limites, dépendances et licences, risques | 11 à 14 |
| [04-plan-tests-materiel.md](04-plan-tests-materiel.md) | Plan de développement, tests par phase, matériel minimal et recommandé, évolutions | 15 à 18 |

## 2. Synthèse exécutive

### 2.1 Les décisions structurantes

1. **Cœur natif unique en C++20, nommé « Zu Core »**, partagé entre Android et Windows. Il contient tous les moteurs : transport, synchronisation, composition, audio, encodage, enregistrement, diffusion et état de production. **[DÉCISION PROPOSÉE]**
2. **Backends matériels natifs par plateforme, sans couche générique lourde** :
   - Android : Camera2, MediaCodec, OpenGL ES 3.x, AAudio via Oboe ;
   - Windows : Media Foundation et D3D11 Video, Direct3D 11, WASAPI.
   **[DÉCISION PROPOSÉE]**
3. **L'interface ne touche jamais aux pixels.** L'interface utilisateur (Flutter, à confirmer par un spike en Phase 0) est un *client* du cœur. Elle affiche des textures GPU produites par le compositeur et envoie des commandes. Le mode Simple, le mode Pro, la télécommande et le moniteur passent par **la même API de commandes**. **[DÉCISION PROPOSÉE — validée par une porte en Phase 0]**
4. **Transport local : SRT en mode live**, avec charge utile MPEG-TS (H.264/H.265 + Opus), un seul port UDP d'écoute sur la régie et un identifiant de flux (`streamid`) par caméra. Un **double flux par caméra** est prévu : flux principal haute qualité et flux proxy léger pour le Multiview. **[DÉCISION PROPOSÉE]**
5. **Canal de contrôle séparé** : WebSocket sur TLS, messages JSON versionnés, état de production centralisé avec numéro de révision. Ce canal porte le tally, les commandes caméra, la télécommande et la supervision. **[DÉCISION PROPOSÉE]**
6. **Synchronisation fondée sur une horloge commune.** La régie est l'horloge maître. Les caméras se synchronisent selon un mécanisme de type NTP sur le canal de contrôle et horodatent leurs images et échantillons à la capture. La régie restitue toutes les sources avec un **retard de restitution commun**, et l'audio des caméras distantes est rééchantillonné de façon asynchrone pour compenser la dérive. **[DÉCISION PROPOSÉE]**
7. **Zéro copie CPU des images vidéo** sur tout le chemin critique : décodeur matériel → texture → compositeur → encodeur matériel. **[DÉCISION PROPOSÉE]**
8. **Un encodage unique par profil de sortie**, distribué à l'enregistrement et aux 1 à 3 destinations. Chaque destination a son propre fil d'exécution et sa propre file d'attente : la panne de l'une ne bloque jamais les autres. **[DÉCISION PROPOSÉE]**
9. **Pas de base de données embarquée.** Un projet est un dossier contenant un JSON versionné et des médias. Les secrets sont stockés dans le coffre de l'OS (Android Keystore, Windows DPAPI). Ni MySQL, ni SQLite. **[DÉCISION PROPOSÉE]**

### 2.2 Avis franc sur le périmètre

- Le cahier des charges décrit, au complet, un produit du niveau de vMix **plus** une application caméra professionnelle **plus** un intercom. C'est un travail de **plusieurs années** pour une petite équipe. Le phasage en 8 étapes est la bonne réponse. J'y ajoute une **Phase 0 de prototypes techniques (« spikes ») à portée limitée**, qui doit valider les choix risqués avant d'écrire le moindre moteur définitif.
- **Le Wi-Fi est la première limite physique**, avant le CPU et le GPU. Seize caméras en 1080p sur un seul point d'accès Wi-Fi sont théoriquement possibles avec un Wi-Fi 6 propre et bien configuré, mais **pas garanties**. Le dimensionnement réseau fait partie du produit : assistant de configuration, mesures, recommandations.
- **La 4K multicaméra par Wi-Fi n'est pas un objectif réaliste pour le direct.** Je recommande la 4K en *enregistrement local sur le téléphone* et une transmission en 1080p.
- **Un téléphone utilisé comme régie** convient au mode Simple et à de petites productions (2 à 4 caméras). Le mode Pro complet vise la tablette haut de gamme et le PC.
- **Certaines fonctions sont coûteuses et devraient être repoussées** : source « page Web », capture de fenêtre sur Android, NDI, LUT 3D sur entrée de gamme, stinger avec couche alpha. Elles sont classées en Phase 6 ou 7, ou présentées comme optionnelles.

### 2.3 Arbitrages que je te demande avant la Phase 0

| # | Question | Ma recommandation |
|---|---|---|
| A1 | Couche d'interface : Flutter (BSD, un seul code Android + Windows) ou Qt 6 Quick (LGPL/commercial, intégration GPU plus directe) ? | **Flutter**, sous réserve du spike P0-4 (textures externes sur Android et Windows). Qt Quick reste la solution de repli. |
| A2 | Plateforme de la première régie : Android ou Windows ? | **Les deux dès la Phase 2.** Les caméras Android et la régie Android sont développées en premier, le backend Windows suit dès la Phase 2 pour éviter une surprise de portabilité tardive. |
| A3 | Codec audio du transport : Opus (léger, faible latence) ou PCM (sans perte, ~1,5 Mb/s par caméra) ? | **Opus 48 kHz à 192–256 kb/s** par défaut, PCM en option ultérieure. |
| A4 | Serveur de relais multistream : composant Zu autonome, ou intégration à l'infrastructure xGO LIVE NEXT ? | Un **relais Zu autonome et minimal** (ingestion SRT, remultiplexage vers RTMP/RTMPS sans réencodage), conçu pour pouvoir être hébergé par xGO LIVE NEXT. |
| A5 | iOS : hors périmètre confirmé ? | **Hors périmètre** pour la version 1. Le cœur C++ ne l'empêche pas pour la suite. |
| A6 | Équipe et calendrier réels | Nécessaires pour transformer les efforts indicatifs du fichier 04 en planning. |
| A7 | Statut juridique de Zu : GLIS VISION ou xGo Africa ? | À clarifier avant toute distribution publique (licences, signature du code, comptes des magasins d'applications). |

## 3. Philosophie traduite en invariants techniques

Ces invariants devront être vérifiés par des tests automatiques ou des tests de banc :

1. **I-1** — Le fil d'exécution de l'interface ne bloque jamais le compositeur, le mixeur audio ou les sorties, et inversement.
2. **I-2** — La perte d'une caméra, d'une destination, d'une télécommande ou d'un moniteur n'arrête jamais PROGRAM ni l'enregistrement.
3. **I-3** — Le bus d'intercom ne peut pas être routé vers PROGRAM, que ce soit par erreur de configuration ou par commande distante. C'est garanti par le modèle de données, pas seulement par l'interface.
4. **I-4** — Aucune clé de diffusion ni aucun secret n'apparaît dans un journal, un export de projet (sauf choix explicite) ou un message réseau en clair.
5. **I-5** — Toute commande d'état porte un identifiant unique et la révision attendue. Un doublon ou une commande périmée est rejeté sans effet de bord.
6. **I-6** — Un fichier d'enregistrement interrompu reste lisible jusqu'au dernier fragment écrit.
7. **I-7** — Aucune image vidéo du chemin de production n'est recopiée vers la mémoire CPU, sauf dans les cas explicitement listés (miniatures, analyse d'histogramme sous-échantillonnée).
8. **I-8** — Le mode Simple et le mode Pro utilisent les mêmes moteurs et les mêmes commandes.
