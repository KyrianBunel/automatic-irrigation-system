// Trame binaire envoyée par la station (à garder identique dans Weather_station_Receive.ino).
// Dans un fichier séparé : l'IDE Arduino déclare les fonctions en haut du sketch,
// avant tout typedef écrit dans le .ino.
#pragma once
#include <stdint.h>

#define TRAME_MAGIC 0x57            // 'W'
#define TRAME_VERSION 2
#define MOTIF_DEMARRAGE 0
#define MOTIF_PERIODIQUE 1
#define MOTIF_PLUIE 2
#define CAPTEUR_BME_OK 0x01
#define CAPTEUR_LTR_OK 0x02

typedef struct __attribute__((packed)) {
  uint8_t magic;
  uint8_t version;
  uint8_t motif;
  uint8_t capteurs;         // bits CAPTEUR_*_OK : valeurs valides
  uint16_t seq;             // numéro de trame, pour repérer les pertes
  int16_t temperature_c100; // °C x 100
  uint16_t humidite_c100;   // % x 100
  uint16_t pression_d10;    // hPa x 10
  uint32_t lux;
  uint32_t basculements;    // cumul des basculements depuis le démarrage
  uint16_t batterie_mv;
} Trame;                    // 22 octets
