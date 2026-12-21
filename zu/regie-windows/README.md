# Zu Régie v0.1 (Windows)

Régie « Simple » (maquette `docs/zu/02-interfaces.md` §10.5), construite sur le spike S3
(`zu/spikes/s3-windows-gpu`) : réception SRT des téléphones Zu Camera, décodage matériel,
PROGRAM en coupe ou en fondu de 0,5 s, enregistrement H.264 matériel. Aucune image vidéo ne
passe par la mémoire CPU.

## Utilisation

- Lancer `zu_regie.exe` : écoute SRT sur les ports 7401 (flux principal) et 7403 (proxy).
- Sur le téléphone, saisir l'adresse affichée en haut à droite, puis DÉMARRER.
- Clic sur une vignette (ou touches 1 à 9) : la caméra passe à l'antenne.
- Boutons « Coupe » / « Fondu 0,5 s » (touche F).
- ENREGISTRER (touche R) : fichier `Vidéos\Zu\Zu_AAAA-MM-JJ_hh-mm-ss.ts`.
- Le tally (« à l'antenne ») est renvoyé à chaque téléphone sur sa connexion SRT.
- La régie s'annonce chaque seconde en UDP (port 7400) pour que les téléphones la trouvent.

Options : `--srt PORT`, `--file F.ts` (source fichier en boucle), `--latency MS`,
`--bitrate KBPS`, `--out-dir DOSSIER`, `--csv F.csv`. Journal : `%LOCALAPPDATA%\Zu\zu_regie.log`.

## Compilation (Zig, voir le spike S3 §3.3)

```
cmake -S zu/regie-windows -B build-regie -G Ninja -DCMAKE_TOOLCHAIN_FILE=zu/regie-windows/tools/zig-windows/windows-zig.cmake -DCMAKE_BUILD_TYPE=Release "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
cmake --build build-regie
```
