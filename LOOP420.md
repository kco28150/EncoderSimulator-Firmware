# Simulateur 4-20 mA 3 voies — fiche matériel et firmware

Carte fille pilotée par la NUCLEO-F411RE (celle du simulateur de codeur). Chaque voie se comporte comme un
**transmetteur 2 fils** branché sur une embase du récepteur Explofor4 : broche 12 V et broche signal
(R de 100 Ω vers l'ADC du H743). La carte absorbe le courant, elle ne fournit aucune tension de boucle.

## 1. Étage d'une voie (référencé sur la broche signal)

```
 Embase 12 V ──►|──┬─── Drain Q1 (NMOS)
   (D1 Schottky)   │       │ Gate ◄─ [1 kΩ] ◄─ OUT  U2 (ampli, 5 V isolé)
   TVS 15 V ───────┘       │                       ▲ IN+ ◄─ [1 kΩ]─┬─ Vdac (U1 MCP4921, Vref 1,25 V)
   entre 12 V et signal   Source Q1 ──┬───────────┘ IN−           100 nF
                                      │
                                   Rs = 49,9 Ω (0,1 %, 25 ppm/°C)
                                      │
 Embase signal ◄──────────────────────┴── GND_iso de la voie (U1, U2, ISO7731, sortie du DC/DC)

 Nucleo : SCK (PC10) et MOSI (PC12) en parallèle sur les 3 isolateurs, CS1/2/3 = PC6/PC7/PC8
          ─► ISO7731 (3 voies avant) ─► U1 (SCK, SDI, CS)
 5 V Nucleo ─► DC/DC isolé 5→5 V 1 W (un par voie) ─► 5 V isolé de la voie
```

I = Vdac / Rs. Vdac = code × 1,25 V / 4096, donc **6,10 µA par pas = 0,15 bar** sur 400 bar.
Le DAC couvre 0 à 25 mA ; le firmware limite à 24 mA.

## 2. Nomenclature par voie (valeurs de départ, à valider sur datasheet)

| Rep. | Fonction | Valeur / famille |
|---|---|---|
| U1 | DAC 12 bits SPI | MCP4921 (Vref externe 1,25 V, gain 1x) |
| U2 | Ampli, offset ≤ 0,5 mV, RRIO 5 V | OPA388 ou équivalent zéro-dérive |
| Q1 | NMOS canal N, 30–60 V, Vgs(th) ≤ 1,5 V, SOT-223, Id ≥ 100 mA | à choisir (dissipation 0,2 W max) |
| Rs | Résistance de mesure | 49,9 Ω (E96), 0,1 %, 25 ppm/°C, ≥ 0,25 W |
| Vref | Référence de tension | 1,25 V, ≤ 0,1 % (ex. REF3012) |
| ISO | Isolateur numérique 3 voies avant | ISO7731 ou équivalent |
| DC/DC | Isolé 5 V → 5 V, 1 W, ≥ 1 kV | un par voie |
| D1 | Schottky 40 V (anti-inversion) | type SS14 |
| TVS | Entre 12 V et signal | 15 V unidirectionnelle (type SMAJ15A) |
| Divers | Rgate 1 kΩ, filtre 1 kΩ + 100 nF sur Vdac, découplages 100 nF + 10 µF | compensation de l'ampli à régler au banc |

## 3. Alimentation et isolement

- Les embases n'ont **aucune broche de masse** : le GND de chaque voie est sa broche signal, à 0,4–2,4 V au-dessus de la masse
  du récepteur. La carte doit donc être isolée de la Nucleo et **chaque voie de ses voisines**.
- Le courant de l'électronique vient du DC/DC isolé, il se referme dans le domaine isolé et ne passe pas dans la boucle.
  Seul le courant régulé traverse la boucle : le budget de 4 mA minimum ne compte pas.
- Marge de tension à 24 mA : 11,4 V − 0,35 V (D1) − 1,2 V (Rs) − 2,4 V (100 Ω récepteur) ≈ 7,4 V pour Q1.
- Alimentation du boîtier : 12 V → buck 5 V → E5V de la Nucleo (et entrée des 3 DC/DC). Attention à JP5 pour ne pas
  avoir USB et 12 V en conflit.

## 4. Brochage Nucleo (libre dans le `.ioc`)

| Signal | Broche | Remarque |
|---|---|---|
| SCK | PC10 | SPI3, AF6, mode 0, 6,25 MHz |
| MOSI | PC12 | SPI3, AF6 |
| CS voie 1 / 2 / 3 | PC6 / PC7 / PC8 | sorties, actives à 0 |
| MISO | PC11 | non utilisé |

SPI3 est configuré dans `LOOP_Init()` (pas de modification de CubeMX). Envoi par polling depuis la boucle principale :
l'interruption TIM2 du codeur n'est pas perturbée.

## 5. Commandes série (115200 8N1, comme le codeur)

| Commande | Rôle |
|---|---|
| `AO n x` | voie n (1..3) : courant x en mA (0..24) |
| `P n x` | voie n : pression x en bar (−6,25 % .. +125 % de l'échelle) |
| `PFS n x` | échelle (20 mA) de la voie en bar, 1..10000, mémorisée en flash (défaut 400) |
| `FAULT n OPEN\|LO\|HI\|OFF` | rupture de fil (0 mA), défaut bas (3,5 mA), défaut haut (21,5 mA), retour normal |
| `LOOP [n]` | état des voies |
| `CAL n RAW x` / `LO m` / `HI m` / `OFS m` / `CLR` | calibration au multimètre (section 6) |

Au démarrage les 3 voies sont à 4 mA (0 bar). Les échelles et la calibration sont sauvegardées par `SETTINGS_Task`
quand le codeur est à l'arrêt. Les consignes de courant ne sont pas mémorisées.

## 6. Calibration (une fois par voie, multimètre en série dans la boucle)

1. `CAL 1 CLR`
2. `CAL 1 RAW 4`, lire le courant, puis `CAL 1 LO <lecture>`
3. `CAL 1 RAW 20`, lire le courant, puis `CAL 1 HI <lecture>` : le gain et l'offset sont calculés et appliqués
4. Vérifier : `AO 1 12`, lire le courant, `LOOP 1`

Calibration à 1 point seulement : `CAL 1 RAW 4`, lire, `CAL 1 OFS <lecture>` (corrige l'offset, gain inchangé).

## 7. Budget d'erreur (cible : 1 bar sur 400 bar = 40 µA)

| Source | Ordre de grandeur |
|---|---|
| Quantification 12 bits | ±0,08 bar |
| Rs 0,1 % + référence 0,1 % + dérives | ≈ 0,5 à 1 bar sans calibration, < 0,3 bar avec |
| Offset ampli (≤ 0,5 mV / 49,9 Ω) | ≤ 10 µA ≈ 0,25 bar |
| Offset et gain du DAC | quelques mV possibles : calibration conseillée |
| R de 100 Ω du récepteur à 0,1 % | ±0,4 bar à 400 bar (côté récepteur) |

## 8. À valider avant fabrication

- Trame MCP4921 (b13 = 1 gain 1x, b12 = 1 actif, Vref non bufferisée) et timings, relus sur la datasheet.
- Stabilité de la boucle ampli + Q1 (résistance de grille, condensateur de compensation) : simulation puis banc.
- Tolérance du 12 V du récepteur (au moins 11,4 V) et vers quel nœud va la R de 100 Ω.
- Dissipation de Q1 (≈ 0,2 W) et isolement des DC/DC.
- Le firmware n'a été testé que sur PC (conversions, calibration, compilation) : pas encore sur la carte.
