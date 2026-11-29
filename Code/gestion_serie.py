"""Passerelle station météo : récepteur LoRa (port série USB) -> MQTT.

Nouvelle station (trame binaire décodée par le récepteur) :
  METEO v=2 seq=12 motif=1 capteurs=3 t=2134 h=5520 p=10132 lux=1234 basc=42 batt=3952 rssi=-80 snr=7
Ancienne station (texte) :
  Temp: 21.30C, Hum: 55.00%, Press: 1013.20Hpa, Lum: 1234.00Lux, Rain 0.00mm, Batt: 3.95V

La station envoie le CUMUL des basculements du pluviomètre : ce script calcule la pluie
tombée entre deux messages et tient un historique (fichier etat_pluie.json) pour publier
la pluie de la dernière heure, des 24 h et des 48 h.

Topics publiés (retenus) sous arrosage/weather/ : temperature, humidite, pression, luminosite,
pluie (1 h), pluie_24h, pluie_48h, batterie_tension, batterie_pourcent, rssi, horodatage.
Un début de pluie est signalé sur arrosage/weather/evenement ("debut_pluie", non retenu).
"""

import json
import re
import time
from datetime import datetime, timedelta

import serial

import commun

MOTIF_ANCIEN = re.compile(
    r"Temp: ([\d.-]+)C, Hum: ([\d.]+)%, Press: ([\d.]+)Hpa, Lum: ([\d.]+)Lux, "
    r"Rain ([\d.]+)mm, Batt: ([\d.]+)V"
)
MOTIF_NOUVEAU = re.compile(r"^METEO ((?:\w+=-?\d+\s*)+)$")

CAPTEUR_BME_OK = 0x01
CAPTEUR_LTR_OK = 0x02
MOTIF_PLUIE = 2

# Courbe de décharge LiPo : tension (V) pour 0 %, 2 %, ... 100 %
TENSIONS = [3.30, 3.42, 3.54, 3.61, 3.63, 3.65, 3.67, 3.69, 3.70, 3.71, 3.72, 3.72, 3.73,
            3.74, 3.74, 3.75, 3.76, 3.77, 3.77, 3.78, 3.79, 3.80, 3.81, 3.81, 3.82, 3.83,
            3.84, 3.85, 3.85, 3.86, 3.87, 3.88, 3.89, 3.90, 3.91, 3.92, 3.93, 3.94, 3.95,
            3.96, 3.97, 4.00, 4.03, 4.06, 4.08, 4.10, 4.13, 4.16, 4.18, 4.21, 4.24]
POURCENTS = list(range(0, 102, 2))

PLUIE_MAX_PAR_MESSAGE_MM = 150.0   # au-delà : valeur aberrante, ignorée


def pourcentage_batterie(tension):
    """Interpolation linéaire dans la courbe de décharge."""
    if tension <= TENSIONS[0]:
        return 0
    if tension >= TENSIONS[-1]:
        return 100
    for k in range(1, len(TENSIONS)):
        v0, v1 = TENSIONS[k - 1], TENSIONS[k]
        if v0 <= tension <= v1:
            if v1 == v0:
                return POURCENTS[k]
            p0, p1 = POURCENTS[k - 1], POURCENTS[k]
            return int(p0 + (tension - v0) * (p1 - p0) / (v1 - v0))
    return 100


class CompteurPluie:
    """Transforme le cumul de basculements en millimètres, avec historique sur 48 h."""

    def __init__(self, chemin, mm_par_basculement, log=None):
        self.chemin = chemin
        self.mm = float(mm_par_basculement)
        self.log = log
        self.dernier = None          # dernier cumul reçu
        self.historique = []         # [[horodatage ISO, mm], ...]
        try:
            with open(chemin, encoding="utf-8") as f:
                d = json.load(f)
            self.dernier = d.get("dernier")
            self.historique = d.get("historique", [])
        except (OSError, ValueError):
            pass

    def enregistrer(self):
        try:
            with open(self.chemin, "w", encoding="utf-8") as f:
                json.dump({"dernier": self.dernier, "historique": self.historique}, f)
        except OSError as e:
            if self.log:
                self.log.warning("Impossible d'enregistrer %s : %s", self.chemin, e)

    def ajouter(self, cumul, maintenant):
        """Retourne la pluie (mm) tombée depuis le message précédent."""
        if self.dernier is None:
            delta = 0                      # premier message : sert de référence
        elif cumul >= self.dernier:
            delta = cumul - self.dernier
        else:
            delta = cumul                  # station redémarrée : le compteur est reparti de 0
        self.dernier = cumul
        pluie = round(delta * self.mm, 2)
        if pluie > PLUIE_MAX_PAR_MESSAGE_MM:
            if self.log:
                self.log.warning("Pluie aberrante ignorée (%.1f mm en un message)", pluie)
            pluie = 0.0
        if pluie:
            self.historique.append([maintenant.isoformat(timespec="seconds"), pluie])
        limite = maintenant - timedelta(hours=48)
        self.historique = [h for h in self.historique if datetime.fromisoformat(h[0]) >= limite]
        self.enregistrer()
        return pluie

    def cumul(self, heures, maintenant):
        limite = maintenant - timedelta(hours=heures)
        return round(sum(mm for t, mm in self.historique if datetime.fromisoformat(t) >= limite), 2)


def analyser_nouveau(ligne):
    """Ligne 'METEO k=v ...' -> dict d'entiers, ou None."""
    m = MOTIF_NOUVEAU.match(ligne.strip())
    if not m:
        return None
    champs = dict(paire.split("=") for paire in m.group(1).split())
    try:
        return {k: int(v) for k, v in champs.items()}
    except ValueError:
        return None


def mesures_nouvelle_trame(c, compteur, maintenant):
    """Dict de mesures à publier à partir d'une trame de la nouvelle station."""
    mesures = {}
    if c.get("capteurs", 0) & CAPTEUR_BME_OK:
        mesures["temperature"] = round(c["t"] / 100, 2)
        mesures["humidite"] = round(c["h"] / 100, 1)
        mesures["pression"] = round(c["p"] / 10, 1)
    if c.get("capteurs", 0) & CAPTEUR_LTR_OK:
        mesures["luminosite"] = c["lux"]
    if "basc" in c:
        compteur.ajouter(c["basc"], maintenant)
        mesures["pluie"] = compteur.cumul(1, maintenant)
        mesures["pluie_24h"] = compteur.cumul(24, maintenant)
        mesures["pluie_48h"] = compteur.cumul(48, maintenant)
    if "batt" in c:
        tension = c["batt"] / 1000
        mesures["batterie_tension"] = round(tension, 3)
        mesures["batterie_pourcent"] = pourcentage_batterie(tension)
    if "rssi" in c:
        mesures["rssi"] = c["rssi"]
    mesures["horodatage"] = maintenant.isoformat(timespec="seconds")
    return mesures


def analyser_ancien(ligne, maintenant):
    m = MOTIF_ANCIEN.search(ligne)
    if not m:
        return None
    temperature, humidite, pression, luminosite, pluie, tension = (float(x) for x in m.groups())
    return {
        "temperature": temperature,
        "humidite": humidite,
        "pression": pression,
        "luminosite": luminosite,
        "pluie": pluie,
        "batterie_tension": tension,
        "batterie_pourcent": pourcentage_batterie(tension),
        "horodatage": maintenant.isoformat(timespec="seconds"),
    }


def main():
    cfg = commun.charger_config()
    log = commun.journal("meteo")
    port, vitesse = cfg["serie"]["port"], int(cfg["serie"]["vitesse"])
    compteur = CompteurPluie(commun.DOSSIER / "etat_pluie.json",
                             cfg["station"]["mm_par_basculement"], log)
    client = commun.creer_client_mqtt("arrosage-meteo", cfg)
    dernier_seq = None

    while True:
        try:
            with serial.Serial(port, vitesse, timeout=2) as ser:
                log.info("Liaison série ouverte sur %s à %d bauds", port, vitesse)
                while True:
                    ligne = ser.readline().decode("utf-8", errors="ignore").strip()
                    if not ligne:
                        continue
                    maintenant = datetime.now()
                    champs = analyser_nouveau(ligne)
                    if champs is not None:
                        seq = champs.get("seq")
                        if dernier_seq is not None and seq is not None:
                            perdus = (seq - dernier_seq - 1) % 65536
                            if 0 < perdus < 1000:
                                log.warning("%d trame(s) de la station perdue(s)", perdus)
                        dernier_seq = seq
                        mesures = mesures_nouvelle_trame(champs, compteur, maintenant)
                        if champs.get("motif") == MOTIF_PLUIE:
                            client.publish(commun.TOPIC_METEO + "evenement", "debut_pluie")
                            log.info("Début de pluie signalé par la station")
                    else:
                        mesures = analyser_ancien(ligne, maintenant)
                        if mesures is None:
                            log.debug("Trame ignorée : %s", ligne)
                            continue
                    for cle, val in mesures.items():
                        client.publish(commun.TOPIC_METEO + cle, str(val), retain=True)
                    log.info("Station : %s °C, pluie 1 h %s mm, 48 h %s mm, batterie %s %%",
                             mesures.get("temperature", "?"), mesures.get("pluie", "?"),
                             mesures.get("pluie_48h", "?"), mesures.get("batterie_pourcent", "?"))
        except (serial.SerialException, OSError) as e:
            log.error("Erreur série (%s), nouvel essai dans 5 s", e)
            time.sleep(5)


if __name__ == "__main__":
    main()
