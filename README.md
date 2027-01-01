# Video Segmenter - HLS

Outil de segmentation vidéo pour streaming HLS (HTTP Live Streaming), sans réencodage.

## Description

Le projet contient deux programmes :

- `video_segmenter` : découpe UNE vidéo en segments MPEG-TS et génère une playlist M3U8.
- `video_service` : service qui surveille un dossier, met les vidéos en file et lance `video_segmenter` (en parallèle) sur chacune. Il remplace l'ancien script `video_processor.sh`.

## Compilation

Dépendances : CMake, un compilateur C, FFmpeg (libavformat, libavcodec, libavutil).

```bash
# macOS : brew install ffmpeg cmake
# Debian/Ubuntu : sudo apt-get install cmake build-essential pkg-config libavformat-dev libavcodec-dev libavutil-dev

cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

`video_service` utilise inotify : il se compile et se lance sous Linux (ou dans Docker).

## Utilisation avec Docker

```bash
docker build -t video_segmenter .
docker run --rm \
  -v ./data/uploads:/data/uploads -v ./data/streams:/data/streams \
  -e WATCH_DIR=/data/uploads -e OUTPUT_DIR=/data/streams \
  video_segmenter
```

L'image lance `video_service watch`. Déposez un fichier `.mp4` dans le dossier surveillé.

## video_service

Commandes :

- `video_service watch` : surveillance continue (par défaut dans Docker)
- `video_service once` : traite les vidéos présentes, puis s'arrête
- `video_service cleanup [jours]` : supprime les anciens fichiers

Variables d'environnement (valeur par défaut entre parenthèses) :

| Variable | Rôle |
| --- | --- |
| `WATCH_DIR` | dossier surveillé |
| `OUTPUT_DIR` | dossier de sortie des segments |
| `SEGMENT_DURATION` (10) | durée d'un segment, en secondes |
| `MAX_SEGMENTS` (0) | segments max dans la playlist (0 = tous) |
| `EXTENSION` (.ts) | extension des segments |
| `MAX_PARALLEL` (2) | nombre de vidéos traitées en même temps |
| `STABILITY_CHECK` (1) | attendre que le fichier ne change plus (0 si dépôt par renommage) |
| `SEGMENT_TIMEOUT` (1800) | durée max par vidéo, en secondes |
| `POLL_INTERVAL` (30) | période de rescan du dossier, en secondes |
| `RETENTION_DAYS` (7) | durée de conservation des fichiers traités |
| `CLEANUP_INTERVAL` (3600) | période du nettoyage, en secondes |
| `SEGMENTER_PIPELINE` (0) | 1 : un thread lit le fichier pendant qu'un autre écrit les segments |
| `LOG_FILE`, `LOCK_FILE`, `PROCESSING_DIR`, `DONE_DIR`, `ERROR_DIR`, `SEGMENTER` | chemins (par défaut à côté de l'exécutable) |

## video_segmenter (une vidéo)

```bash
./build/video_segmenter <input> <output_dir> <index.m3u8> <base_name> <.ext> [segment_duration] [max_segments]
```

- `input` : fichier vidéo source (MP4)
- `output_dir` : dossier de sortie des segments
- `index.m3u8` : chemin de la playlist
- `base_name` : préfixe des segments
- `.ext` : extension des segments (généralement `.ts`)
- `segment_duration` : durée de chaque segment en secondes
- `max_segments` : (optionnel) nombre max de segments dans la playlist (0 = tous)

Mettre `SEGMENTER_PIPELINE=1` dans l'environnement active le thread de lecture séparé.

## Structure du dossier surveillé

```
WATCH_DIR/                 déposez vos MP4 ici
├── processing/            vidéos en cours de traitement
├── done/                  vidéos traitées avec succès
└── error/                 vidéos en erreur

OUTPUT_DIR/
└── nom_video/
    ├── nom_video-1.ts
    ├── nom_video-2.ts
    ├── ...
    ├── nom_video.m3u8     écrite à la fin : sa présence prouve que tous les segments existent
    └── info.txt
```

## Tests

Tous les tests d'un coup, dans Docker (Linux, inotify disponible) :

```bash
docker build --target tests .
```

Ou en local (Linux) :

```bash
cmake -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

`-DBUILD_TESTS=OFF` ne compile que le programme (c'est ce que fait l'image finale).

## Lecture des segments

```bash
ffplay output/nom_video.m3u8
```
