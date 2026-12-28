#!/bin/bash

#############################################
# Video Processor : Script de surveillance
# Traite automatiquement les MP4 d'un dossier
#############################################

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Chemins configurables via variables d'environnement, avec fallback dev
WATCH_DIR="${WATCH_DIR:-$SCRIPT_DIR/tmp/videos}"
OUTPUT_DIR="${OUTPUT_DIR:-$SCRIPT_DIR/var/www/html/streams}"
PROCESSING_DIR="${PROCESSING_DIR:-$WATCH_DIR/processing}"
DONE_DIR="${DONE_DIR:-$WATCH_DIR/done}"
ERROR_DIR="${ERROR_DIR:-$WATCH_DIR/error}"
LOG_FILE="${LOG_FILE:-$SCRIPT_DIR/var/log/video_processor.log}"
LOCK_FILE="${LOCK_FILE:-$SCRIPT_DIR/var/run/video_processor.lock}"
SEGMENTER="${SEGMENTER:-$SCRIPT_DIR/usr/local/bin/video_segmenter}"

# Paramètres de segmentation
SEGMENT_DURATION="${SEGMENT_DURATION:-10}"
MAX_SEGMENTS="${MAX_SEGMENTS:-0}"
EXTENSION="${EXTENSION:-.ts}"
POLL_INTERVAL="${POLL_INTERVAL:-30}"
# Nombre de segmentations simultanées (1 = une vidéo à la fois)
MAX_PARALLEL="${MAX_PARALLEL:-2}"
# 0 : pas de contrôle de stabilité (fichiers déposés par renommage atomique, comme le backend)
STABILITY_CHECK="${STABILITY_CHECK:-1}"

# Nettoyage automatique en mode watch : durée de conservation (jours) et fréquence (secondes)
RETENTION_DAYS="${RETENTION_DAYS:-7}"
CLEANUP_INTERVAL="${CLEANUP_INTERVAL:-3600}"

# Nom du fichier que inotify vient d'annoncer comme complet (voir watch_mode).
# Il est alors traité sans le contrôle de stabilité de 2 s.
READY_FILE=""

log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $1" | tee -a "$LOG_FILE"
}

error() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] ERROR: $1" | tee -a "$LOG_FILE" >&2
}

init_directories() {
    mkdir -p "$WATCH_DIR" "$OUTPUT_DIR" "$PROCESSING_DIR" "$DONE_DIR" "$ERROR_DIR"
    mkdir -p "$(dirname "$LOG_FILE")"
    mkdir -p "$(dirname "$LOCK_FILE")"
    touch "$LOG_FILE"
}

# Heure en millisecondes (GNU date). macOS n'a pas %N : on retombe sur la seconde.
now_ms() {
    local t
    t=$(date +%s%3N 2>/dev/null)
    case "$t" in
        ""|*N*) echo $(( $(date +%s) * 1000 )) ;;
        *)      echo "$t" ;;
    esac
}

file_size() {
    if [[ "$OSTYPE" == "darwin"* ]]; then
        stat -f%z "$1" 2>/dev/null || echo 0
    else
        stat -c%s "$1" 2>/dev/null || echo 0
    fi
}

is_file_stable() {
    local file="$1"

    if [ ! -f "$file" ]; then
        log "Fichier introuvable: $file"
        return 1
    fi

    local size1 size2
    if [[ "$OSTYPE" == "darwin"* ]]; then
        size1=$(stat -f%z "$file" 2>/dev/null || echo 0)
        sleep 2
        size2=$(stat -f%z "$file" 2>/dev/null || echo 0)
    else
        size1=$(stat -c%s "$file" 2>/dev/null || echo 0)
        sleep 2
        size2=$(stat -c%s "$file" 2>/dev/null || echo 0)
    fi

    log "Vérification stabilité: taille1=$size1, taille2=$size2"

    if [ "$size1" -eq "$size2" ] && [ "$size1" -gt 0 ]; then
        return 0
    else
        return 1
    fi
}

acquire_lock() {
    if [ -f "$LOCK_FILE" ]; then
        local pid=$(cat "$LOCK_FILE")
        if kill -0 "$pid" 2>/dev/null; then
            log "Une autre instance est déjà en cours (PID: $pid)"
            return 1
        else
            log "Suppression du verrou obsolète (PID: $pid)"
            rm -f "$LOCK_FILE"
        fi
    fi

    echo $$ > "$LOCK_FILE"
    return 0
}

release_lock() {
    rm -f "$LOCK_FILE"
}

process_video() {
    local input_file="$1"
    local filename=$(basename "$input_file")
    local name_without_ext
    shopt -s nocasematch
    if [[ "$filename" =~ ^(.+)\.mp4$ ]]; then
        name_without_ext="${BASH_REMATCH[1]}"
    else
        name_without_ext="$filename"
    fi
    shopt -u nocasematch

    log "========================================="
    log "Traitement: $filename"
    log "========================================="

    local processing_file="$PROCESSING_DIR/$filename"
    if ! mv "$input_file" "$processing_file"; then
        error "Impossible de déplacer le fichier vers processing"
        return 1
    fi

    local file_bytes
    file_bytes=$(file_size "$processing_file")

    local t_start t_stable t_done
    t_start=$(now_ms)

    # Un renommage dans le dossier (moved_to) est atomique : le fichier est complet, le
    # contrôle est inutile. Un fichier vide passe quand même par la vérification.
    if [ "$STABILITY_CHECK" = "0" ] && [ "$file_bytes" -gt 0 ]; then
        log "Contrôle de stabilité désactivé (STABILITY_CHECK=0)"
    elif [ -n "$READY_FILE" ] && [ "$filename" = "$READY_FILE" ] && [ "$file_bytes" -gt 0 ]; then
        log "Fichier renommé dans le dossier (complet), pas de contrôle de stabilité"
    else
        log "Vérification de la stabilité du fichier..."
        local attempts=0
        local max_attempts=5

        while ! is_file_stable "$processing_file"; do
            attempts=$((attempts + 1))
            if [ $attempts -gt $max_attempts ]; then
                error "Timeout: le fichier n'est pas stable après $((max_attempts * 2)) secondes"
                mv "$processing_file" "$ERROR_DIR/"
                return 1
            fi
            log "Tentative $attempts/$max_attempts - Fichier potentiellement en cours d'écriture, attente..."
        done

        log "Fichier stable, début du traitement"
        file_bytes=$(file_size "$processing_file")
    fi
    t_stable=$(now_ms)

    local output_subdir="$OUTPUT_DIR/$name_without_ext"
    local index_file="$output_subdir/${name_without_ext}.m3u8"

    mkdir -p "$output_subdir"

    log "Lancement de la segmentation..."
    log "Commande: $SEGMENTER \"$processing_file\" \"$output_subdir\" \"$index_file\" \"segment\" \"$EXTENSION\" \"$SEGMENT_DURATION\" \"$MAX_SEGMENTS\""

    if "$SEGMENTER" "$processing_file" "$output_subdir" "$index_file" "segment" "$EXTENSION" "$SEGMENT_DURATION" "$MAX_SEGMENTS" >> "$LOG_FILE" 2>&1; then
        log "Segmentation réussie: $filename"

        mv "$processing_file" "$DONE_DIR/"

        cat > "$output_subdir/info.txt" <<EOF
Fichier source: $filename
Date de traitement: $(date '+%Y-%m-%d %H:%M:%S')
Durée segments: ${SEGMENT_DURATION}s
Index: ${name_without_ext}.m3u8
EOF

        log "Fichiers générés dans: $output_subdir"
        local segments
        segments=$(ls -1 "$output_subdir"/segment-*.ts 2>/dev/null | wc -l)
        log "Nombre de segments: $segments"

        t_done=$(now_ms)
        log "Perf: $filename | $(awk -v b="$file_bytes" -v s="$((t_stable - t_start))" -v g="$((t_done - t_stable))" -v n="$segments" \
            'BEGIN { mb = b / 1048576; sec = (g > 0 ? g : 1) / 1000;
                     printf "taille=%.0f Mo | stabilité=%d ms | segmentation=%d ms | débit=%.1f Mo/s | segments=%d", mb, s, g, mb / sec, n }')"
        return 0
    else
        error "Échec de la segmentation: $filename"
        mv "$processing_file" "$ERROR_DIR/"
        return 1
    fi
}

process_all_videos() {
    local count=0
    local success=0
    local failed=0
    local running=0
    local rc

    # valeur invalide ou nulle : on retombe sur 1 (comportement d'origine)
    case "$MAX_PARALLEL" in
        ''|*[!0-9]*|0) MAX_PARALLEL=1 ;;
    esac

    log "Recherche de vidéos à traiter dans: $WATCH_DIR (parallélisme: $MAX_PARALLEL)"

    shopt -s nocaseglob nullglob
    local videos=("$WATCH_DIR"/*.mp4)
    shopt -u nocaseglob nullglob

    local video
    for video in "${videos[@]}"; do
        [ -f "$video" ] || continue

        # pool plein : on attend qu'une segmentation se termine avant d'en lancer une autre
        if [ "$running" -ge "$MAX_PARALLEL" ]; then
            wait -n
            rc=$?
            running=$((running - 1))
            if [ "$rc" -eq 0 ]; then success=$((success + 1)); else failed=$((failed + 1)); fi
        fi

        count=$((count + 1))
        process_video "$video" &
        running=$((running + 1))
    done

    # attend les segmentations encore en cours
    while [ "$running" -gt 0 ]; do
        wait -n
        rc=$?
        running=$((running - 1))
        if [ "$rc" -eq 0 ]; then success=$((success + 1)); else failed=$((failed + 1)); fi
    done

    if [ $count -gt 0 ]; then
        log "========================================="
        log "Résumé: $count vidéo(s) traitée(s)"
        log "Succès: $success | Échecs: $failed"
        log "========================================="
    else
        log "Aucune vidéo à traiter"
    fi
}

has_pending_videos() {
    shopt -s nocaseglob nullglob
    local files=("$WATCH_DIR"/*.mp4)
    shopt -u nocaseglob nullglob
    [ ${#files[@]} -gt 0 ]
}

watch_mode() {
    log "Mode surveillance activé (Ctrl+C pour arrêter)"

    if ! command -v inotifywait >/dev/null 2>&1; then
        log "inotifywait absent : sondage toutes les ${POLL_INTERVAL}s"
        while true; do
            cleanup_if_due
            process_all_videos
            sleep "$POLL_INTERVAL"
        done
    fi

    log "Surveillance par inotify (filet de sécurité : ${POLL_INTERVAL}s)"
    while true; do
        cleanup_if_due
        process_all_videos
        READY_FILE=""

        # Un fichier arrivé pendant le traitement n'a déclenché aucun événement :
        # on le traite tout de suite, sans attendre
        if has_pending_videos; then
            sleep 1
            continue
        fi

        # Se réveille dès qu'un .mp4 est fermé après écriture (close_write) ou renommé
        # dans le dossier (moved_to). Les fichiers temporaires (.part...) sont ignorés.
        # Le timeout rattrape un événement manqué.
        local event
        event=$(inotifywait -q -t "$POLL_INTERVAL" -e close_write -e moved_to \
            --format '%e|%f' --includei '\.mp4$' "$WATCH_DIR" 2>/dev/null)

        # Seul un renommage prouve que le fichier est complet. Un close_write peut se
        # répéter pendant une écriture en plusieurs fois : le contrôle de stabilité reste actif.
        case "$event" in
            *MOVED_TO*) READY_FILE="${event#*|}" ;;
            *)          READY_FILE="" ;;
        esac
    done
}

cleanup_old_files() {
    local days=${1:-$RETENTION_DAYS}

    case "$days" in
        ''|*[!0-9]*) error "Durée de conservation invalide: '$days'"; return 1 ;;
    esac

    log "Nettoyage des fichiers de plus de $days jours..."

    find "$DONE_DIR" -name "*.mp4" -mtime +"$days" -delete 2>/dev/null
    find "$ERROR_DIR" -name "*.mp4" -mtime +"$days" -delete 2>/dev/null

    # Dossiers de segments (un par vidéo) non modifiés depuis plus de N jours.
    # Un dossier en cours d'écriture a une date récente : il n'est jamais touché.
    if [ -n "$OUTPUT_DIR" ] && [ "$OUTPUT_DIR" != "/" ] && [ -d "$OUTPUT_DIR" ]; then
        local removed
        removed=$(find "$OUTPUT_DIR" -mindepth 1 -maxdepth 1 -type d -mtime +"$days" \
            -print -exec rm -rf {} + 2>/dev/null | wc -l)
        log "Segments supprimés: $(echo "$removed" | tr -d ' ') dossier(s)"
    fi

    log "Nettoyage terminé"
}

# Lance le nettoyage au plus une fois toutes les CLEANUP_INTERVAL secondes
LAST_CLEANUP=-1
cleanup_if_due() {
    if [ "$LAST_CLEANUP" -lt 0 ] || [ $((SECONDS - LAST_CLEANUP)) -ge "$CLEANUP_INTERVAL" ]; then
        cleanup_old_files "$RETENTION_DAYS"
        LAST_CLEANUP=$SECONDS
    fi
}

main() {
    init_directories

    if [ ! -x "$SEGMENTER" ]; then
        error "Le binaire $SEGMENTER n'existe pas ou n'est pas exécutable"
        exit 1
    fi

    if ! acquire_lock; then
        exit 1
    fi

    trap release_lock EXIT INT TERM

    case "${1:-}" in
        watch)
            watch_mode
            ;;
        cleanup)
            cleanup_old_files "${2:-$RETENTION_DAYS}"
            ;;
        *)
            process_all_videos
            ;;
    esac
}

if [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
    cat <<EOF
Usage: $0 [OPTIONS]

OPTIONS:
  (aucun)       Traite tous les MP4 du dossier une seule fois
  watch         Mode surveillance continue (boucle infinie)
  cleanup [N]   Supprime originaux et segments de plus de N jours (défaut: 7)
  -h, --help    Affiche cette aide

ENVIRONMENT VARIABLES:
  WATCH_DIR, OUTPUT_DIR, PROCESSING_DIR, DONE_DIR, ERROR_DIR
  LOG_FILE, LOCK_FILE, SEGMENTER
  SEGMENT_DURATION, MAX_SEGMENTS, EXTENSION, POLL_INTERVAL
  MAX_PARALLEL (défaut 2) : segmentations simultanées
  RETENTION_DAYS (défaut 7), CLEANUP_INTERVAL (défaut 3600)

EXEMPLES:
  $0                    # Traite une fois
  $0 watch              # Surveillance continue
  $0 cleanup 14         # Nettoie les fichiers de +14 jours

LOGS:
  $LOG_FILE
EOF
    exit 0
fi

main "$@"