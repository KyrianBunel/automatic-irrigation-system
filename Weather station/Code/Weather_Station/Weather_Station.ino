/*
 * Station météo LoRa - CubeCell (ASR650x), version basse consommation
 *
 * Principe : la carte dort en permanence et ne se réveille que pour
 *  - une mesure périodique (toutes les 15 min à 3 h selon la batterie) ;
 *  - un basculement de l'auget du pluviomètre (interruption, compté sans quitter la veille) ;
 *    le premier basculement après 1 h sans pluie déclenche un envoi immédiat (« début de pluie »).
 *
 * Économies par rapport à l'ancienne version :
 *  - la radio est mise en veille dès la fin de chaque émission (avant : restait en attente ~0,6 mA) ;
 *  - les capteurs BME280 et LTR390 sont alimentés par Vext et coupés entre deux mesures ;
 *  - plus de delay(1000) ni d'affichage série en fonctionnement normal ;
 *  - trame binaire de 22 octets au lieu de ~90 caractères (émission ~4 fois plus courte) ;
 *  - le pluviomètre est lu directement (plus de module DFRobot I2C alimenté en permanence).
 *
 * Câblage :
 *  - BME280 et LTR390 : VCC sur la broche Vext (et non plus sur 3V3), GND, SDA, SCL ;
 *    (si tu laisses les capteurs sur 3V3, mets CAPTEURS_SUR_VEXT à 0)
 *  - pluviomètre : les deux fils de l'interrupteur à lames souples de l'auget,
 *    l'un sur PIN_PLUVIOMETRE, l'autre sur GND.
 *
 * Trame reçue par Weather_station_Receive, décodée puis transmise au Raspberry Pi.
 */

#include "Arduino.h"
#include "LoRaWan_APP.h"
#include <Wire.h>
#include "Seeed_BME280.h"
#include "DFRobot_LTR390UV.h"
#include "trame.h"

// ============================================================================
// Réglages
// ============================================================================
#define DEBUG 0                      // 1 = messages sur le port série (consomme plus)
#define CAPTEURS_SUR_VEXT 1          // 1 = capteurs alimentés par Vext et coupés entre deux mesures
#define PIN_PLUVIOMETRE GPIO1        // broche reliée à l'auget (ne pas utiliser GPIO6/GPIO7)
#define ANTIREBOND_MS 150            // ignore les rebonds de l'interrupteur
#define DEBUT_PLUIE_APRES_MS (60UL * 60UL * 1000UL)    // 1er basculement après 1 h sec = début de pluie
#define ESPACEMENT_ENVOI_PLUIE_MS (10UL * 60UL * 1000UL)  // au plus un envoi « pluie » par 10 min
#define CORRECTION_TEMPERATURE 0.0f  // l'ancien code retirait 2 °C (capteur toujours allumé, donc chauffé) :
                                     // à recalibrer face à un thermomètre de référence
#define SEUIL_CAPTEURS_MV 3400       // sous cette tension : plus de mesure, seulement la batterie

// Intervalle entre deux mesures selon la batterie (mV)
static uint32_t intervalleSelonBatterie(uint16_t mv) {
  if (mv >= 3900) return 15UL * 60UL * 1000UL;
  if (mv >= 3600) return 30UL * 60UL * 1000UL;
  if (mv >= SEUIL_CAPTEURS_MV) return 60UL * 60UL * 1000UL;
  return 180UL * 60UL * 1000UL;
}

// ============================================================================
// Radio (identique au récepteur)
// ============================================================================
#define RF_FREQUENCY 868000000      // Hz
#define TX_OUTPUT_POWER 14          // dBm : à baisser (10, puis 6...) si le récepteur affiche un RSSI > -90
#define LORA_BANDWIDTH 0            // 125 kHz
#define LORA_SPREADING_FACTOR 7
#define LORA_CODINGRATE 1           // 4/5
#define LORA_PREAMBLE_LENGTH 8
#define LORA_FIX_LENGTH_PAYLOAD_ON false
#define LORA_IQ_INVERSION_ON false
#define TX_TIMEOUT_MS 3000


// ============================================================================
// État
// ============================================================================
DFRobot_LTR390UV ltr390(LTR390UV_DEVICE_ADDR, &Wire);
BME280 bme280;

static RadioEvents_t RadioEvents;
static TimerEvent_t minuterieReveil;

volatile bool mesureDemandee = true;     // première mesure dès le démarrage
volatile bool envoiPluieDemande = false;
volatile bool envoiEnCours = false;
volatile uint32_t basculements = 0;
volatile TimerTime_t dernierBasculement = 0;

static uint8_t prochainMotif = MOTIF_DEMARRAGE;
static uint16_t seq = 0;
static uint32_t intervalle = 30UL * 60UL * 1000UL;
static TimerTime_t debutEnvoi = 0;
static TimerTime_t dernierEnvoiPluie = 0;
static bool envoiPluieFait = false;

#if DEBUG
#define LOG(...) Serial.printf(__VA_ARGS__)
#else
#define LOG(...)
#endif

// ============================================================================
// Interruptions (code le plus court possible)
// ============================================================================
void surReveil() {
  mesureDemandee = true;
}

void surBasculement() {
  TimerTime_t t = TimerGetCurrentTime();
  if (basculements > 0 && (TimerTime_t)(t - dernierBasculement) < ANTIREBOND_MS) return;
  bool debutPluie = (basculements == 0) || ((TimerTime_t)(t - dernierBasculement) > DEBUT_PLUIE_APRES_MS);
  basculements++;
  dernierBasculement = t;
  if (debutPluie) envoiPluieDemande = true;
}

void finEmission() {
  Radio.Sleep();            // indispensable : sinon la radio reste en attente pendant tout le sommeil
  envoiEnCours = false;
}

void OnTxDone(void) { finEmission(); }
void OnTxTimeout(void) { finEmission(); }

// ============================================================================
// Capteurs
// ============================================================================
static void allumerCapteurs() {
#if CAPTEURS_SUR_VEXT
  digitalWrite(Vext, LOW);  // LOW = Vext allumée
  delay(10);
#endif
  Wire.begin();
}

static void eteindreCapteurs() {
  Wire.end();
#if CAPTEURS_SUR_VEXT
  digitalWrite(Vext, HIGH);
#endif
}

static void lireCapteurs(Trame &t) {
  allumerCapteurs();

  // begin() attend 500 ms le démarrage du module (il a son propre microcontrôleur) :
  // c'est l'essentiel du temps d'éveil, mais rapporté à 15-30 min cela reste ~1 µA en moyenne.
  bool ltrOk = (ltr390.begin() == 0);
  if (ltrOk) {
    // 16 bits / 25 ms, gain 1 : mesure rapide, jusqu'à ~150 000 lux (plein soleil)
    ltr390.setALSOrUVSMeasRate(ltr390.e16bit, ltr390.e25ms);
    ltr390.setALSOrUVSGain(ltr390.eGain1);
    ltr390.setMode(ltr390.eALSMode);
  }
  bool bmeOk = bme280.init();

  delay(60);  // première conversion des deux capteurs

  if (bmeOk) {
    float temperature = bme280.getTemperature() + CORRECTION_TEMPERATURE;
    float humidite = bme280.getHumidity();
    float pression = bme280.getPressure() / 100.0f;  // Pa -> hPa
    t.temperature_c100 = (int16_t)(temperature * 100.0f);
    t.humidite_c100 = (uint16_t)(humidite * 100.0f);
    t.pression_d10 = (uint16_t)(pression * 10.0f);
    t.capteurs |= CAPTEUR_BME_OK;
  }
  if (ltrOk) {
    float lux = ltr390.readALSTransformData();
    t.lux = lux < 0 ? 0 : (uint32_t)lux;
    t.capteurs |= CAPTEUR_LTR_OK;
  }

  eteindreCapteurs();
}

// ============================================================================
// Mesure et envoi
// ============================================================================
static void mesurerEtEnvoyer(uint8_t motif) {
  Trame t;
  memset(&t, 0, sizeof(t));
  t.magic = TRAME_MAGIC;
  t.version = TRAME_VERSION;
  t.motif = motif;
  t.seq = seq++;
  t.batterie_mv = getBatteryVoltage();

  if (t.batterie_mv >= SEUIL_CAPTEURS_MV) {
    lireCapteurs(t);
  }
  t.basculements = basculements;  // lecture 32 bits atomique sur Cortex-M0
  intervalle = intervalleSelonBatterie(t.batterie_mv);

  LOG("Envoi seq=%u motif=%u batt=%umV basc=%lu capteurs=%u prochain dans %lu min\r\n",
      t.seq, t.motif, t.batterie_mv, (unsigned long)t.basculements, t.capteurs,
      (unsigned long)(intervalle / 60000UL));

  envoiEnCours = true;
  debutEnvoi = TimerGetCurrentTime();
  Radio.Send((uint8_t *)&t, sizeof(t));
}

static void programmerReveil() {
  TimerStop(&minuterieReveil);
  TimerSetValue(&minuterieReveil, intervalle);
  TimerStart(&minuterieReveil);
}

// ============================================================================
// Arduino
// ============================================================================
void setup() {
#if DEBUG
  Serial.begin(115200);
#endif

#if CAPTEURS_SUR_VEXT
  pinMode(Vext, OUTPUT);
  digitalWrite(Vext, HIGH);  // capteurs éteints au repos
#endif

  // Pluviomètre : résistance de tirage interne, l'auget relie la broche à GND à chaque basculement
  PINMODE_INPUT_PULLUP(PIN_PLUVIOMETRE);
  attachInterrupt(PIN_PLUVIOMETRE, surBasculement, FALLING);

  RadioEvents.TxDone = OnTxDone;
  RadioEvents.TxTimeout = OnTxTimeout;
  Radio.Init(&RadioEvents);
  Radio.SetChannel(RF_FREQUENCY);
  Radio.SetTxConfig(MODEM_LORA, TX_OUTPUT_POWER, 0, LORA_BANDWIDTH,
                    LORA_SPREADING_FACTOR, LORA_CODINGRATE,
                    LORA_PREAMBLE_LENGTH, LORA_FIX_LENGTH_PAYLOAD_ON,
                    true, 0, 0, LORA_IQ_INVERSION_ON, TX_TIMEOUT_MS);
  Radio.Sleep();

  TimerInit(&minuterieReveil, surReveil);
  LOG("Station météo démarrée\r\n");
}

void loop() {
  // Pendant une émission (~60 ms), on reste éveillé ; garde-fou si la radio ne répond pas.
  // (TxDone/TxTimeout sont appelés par interruption : rien à faire ici.)
  if (envoiEnCours) {
    if (TimerGetElapsedTime(debutEnvoi) > TX_TIMEOUT_MS + 1000) {
      LOG("Emission bloquée, radio mise en veille\r\n");
      finEmission();
    }
    return;
  }

  if (mesureDemandee) {
    mesureDemandee = false;
    mesurerEtEnvoyer(prochainMotif);
    prochainMotif = MOTIF_PERIODIQUE;
    programmerReveil();
    return;
  }

  if (envoiPluieDemande) {
    envoiPluieDemande = false;
    if (!envoiPluieFait || TimerGetElapsedTime(dernierEnvoiPluie) >= ESPACEMENT_ENVOI_PLUIE_MS) {
      envoiPluieFait = true;
      dernierEnvoiPluie = TimerGetCurrentTime();
      mesurerEtEnvoyer(MOTIF_PLUIE);
      programmerReveil();  // la mesure périodique suivante repart de cet envoi
    }
    return;
  }

#if DEBUG
  delay(5);  // laisse partir les derniers caractères série
#endif
  lowPowerHandler();  // veille profonde jusqu'à la minuterie ou au prochain basculement
}
