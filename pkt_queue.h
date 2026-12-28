#ifndef PKT_QUEUE_H
#define PKT_QUEUE_H

#include <stddef.h>

#include "libavcodec/avcodec.h"

// File FIFO bornée de paquets FFmpeg entre un thread qui lit (producteur) et un thread qui
// écrit (consommateur). Les paquets changent de propriétaire sans copie des données
// (av_packet_move_ref).
//
// Deux bornes : un nombre maximal de paquets ET un volume maximal d'octets. Sans la seconde,
// un fichier aux images volumineuses (4K, débit élevé) pourrait remplir la mémoire.
// Un paquet plus gros que la borne en octets est accepté seul dans une file vide, sinon
// le producteur resterait bloqué pour toujours.
//
// Fin normale : le producteur appelle pkt_queue_close() ; le consommateur reçoit les paquets
// restants, puis un "fin de flux".
// Fin anormale : si le consommateur s'arrête avant la fin, il appelle pkt_queue_abort() ;
// le producteur est réveillé et reçoit une erreur.

typedef struct PktQueue PktQueue;

PktQueue *pkt_queue_create(size_t max_packets, size_t max_bytes);

// Libère la file et les paquets restants. Les deux threads doivent être terminés.
void pkt_queue_destroy(PktQueue *q);

// Prend le contenu de 'pkt' (qui est alors vide). Bloque si la file est pleine.
// Retourne 0, ou -1 si la file est abandonnée ou fermée ('pkt' reste alors intact).
int pkt_queue_push(PktQueue *q, AVPacket *pkt);

// Déplace le plus ancien paquet dans 'pkt' (vide à l'appel). Bloque si la file est vide.
// Retourne 1 (paquet reçu), 0 (fin de flux : file fermée et vide) ou -1 (abandonnée).
int pkt_queue_pop(PktQueue *q, AVPacket *pkt);

// Le producteur a terminé : plus aucun paquet ne sera ajouté.
void pkt_queue_close(PktQueue *q);

// Le consommateur s'arrête : les paquets restants sont perdus et le producteur est réveillé.
void pkt_queue_abort(PktQueue *q);

#endif
