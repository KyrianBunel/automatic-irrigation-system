/*
 * Récepteur LoRa de la station météo (CubeCell branchée en USB sur le Raspberry Pi)
 *
 * Reçoit la trame binaire de la station (version 2) et l'écrit sur le port série
 * sous forme d'une ligne lisible par gestion_serie.py, avec des valeurs entières :
 *
 *   METEO v=2 seq=12 motif=1 capteurs=3 t=2134 h=5520 p=10132 lux=1234 basc=42 batt=3952 rssi=-80 snr=7
 *
 *   t   : température en °C x 100      h  : humidité en % x 100
 *   p   : pression en hPa x 10         basc : cumul des basculements du pluviomètre
 *   batt: tension batterie en mV       motif : 0 démarrage, 1 périodique, 2 début de pluie
 *   capteurs : bit 1 = BME280 valide, bit 2 = LTR390 valide
 *
 * Les trames texte de l'ancienne station sont toujours retransmises telles quelles.
 */

#include "LoRaWan_APP.h"
#include "Arduino.h"

#define RF_FREQUENCY 868000000      // Hz
#define LORA_BANDWIDTH 0            // 125 kHz
#define LORA_SPREADING_FACTOR 7
#define LORA_CODINGRATE 1           // 4/5
#define LORA_PREAMBLE_LENGTH 8
#define LORA_SYMBOL_TIMEOUT 0
#define LORA_FIX_LENGTH_PAYLOAD_ON false
#define LORA_IQ_INVERSION_ON false
#define BUFFER_SIZE 128

// --- Trame binaire : identique à Weather_Station.ino ---
#define TRAME_MAGIC 0x57
#define TRAME_VERSION 2

typedef struct __attribute__((packed)) {
  uint8_t magic;
  uint8_t version;
  uint8_t motif;
  uint8_t capteurs;
  uint16_t seq;
  int16_t temperature_c100;
  uint16_t humidite_c100;
  uint16_t pression_d10;
  uint32_t lux;
  uint32_t basculements;
  uint16_t batterie_mv;
} Trame;

static RadioEvents_t RadioEvents;
char rxpacket[BUFFER_SIZE];
volatile bool lora_idle = true;

void OnRxDone(uint8_t *payload, uint16_t size, int16_t rssi, int8_t snr) {
  Radio.Sleep();

  if (size == sizeof(Trame) && payload[0] == TRAME_MAGIC && payload[1] == TRAME_VERSION) {
    Trame t;
    memcpy(&t, payload, sizeof(t));
    Serial.printf("METEO v=%u seq=%u motif=%u capteurs=%u t=%d h=%u p=%u lux=%lu basc=%lu batt=%u rssi=%d snr=%d\r\n",
                  t.version, t.seq, t.motif, t.capteurs, t.temperature_c100, t.humidite_c100,
                  t.pression_d10, (unsigned long)t.lux, (unsigned long)t.basculements,
                  t.batterie_mv, rssi, snr);
  } else {
    // Ancienne station (trame texte) ou paquet inconnu
    if (size >= BUFFER_SIZE) size = BUFFER_SIZE - 1;  // protège contre un paquet trop long
    memcpy(rxpacket, payload, size);
    rxpacket[size] = '\0';
    Serial.printf("%s, RSSI: %d, length: %d\r\n", rxpacket, rssi, size);
  }
  lora_idle = true;
}

void setup() {
  Serial.begin(115200);

  RadioEvents.RxDone = OnRxDone;
  Radio.Init(&RadioEvents);
  Radio.SetChannel(RF_FREQUENCY);
  Radio.SetRxConfig(MODEM_LORA, LORA_BANDWIDTH, LORA_SPREADING_FACTOR,
                    LORA_CODINGRATE, 0, LORA_PREAMBLE_LENGTH,
                    LORA_SYMBOL_TIMEOUT, LORA_FIX_LENGTH_PAYLOAD_ON,
                    0, true, 0, 0, LORA_IQ_INVERSION_ON, true);
}

void loop() {
  if (lora_idle) {
    lora_idle = false;
    Radio.Rx(0);  // écoute continue (le récepteur est alimenté par l'USB du Raspberry Pi)
  }
}
