/**
  ******************************************************************************
  * @file    loop420.h
  * @brief   Simulateur de 3 capteurs 4-20 mA 2 fils (carte fille) pilotes en
  *          SPI3 : un DAC 12 bits MCP4921 par voie, isole (ISO7731 + DC/DC),
  *          qui commande un etage tension-courant (I = Vdac / Rs).
  *
  *   Brochage Nucleo : PC10 SCK, PC12 MOSI (communs aux 3 isolateurs),
  *                     PC6 / PC7 / PC8 = CS voie 1 / 2 / 3 (actifs a 0).
  *   PC11 (MISO) n'est pas utilise.
  ******************************************************************************
  */
#ifndef LOOP420_H
#define LOOP420_H

#include <stdint.h>
#include <stdbool.h>

#define LOOP_CH_COUNT     3u

/* Constantes materielles : a ajuster si Rs ou Vref changent. */
#define LOOP_RS_OHM       49.9f      /* resistance de mesure (source du NMOS)        */
#define LOOP_VREF_V       1.25f      /* reference du MCP4921 (pleine echelle 4096)    */
#define LOOP_DAC_STEPS    4096u
#define LOOP_I_MAX_MA     24.0f      /* limite logicielle du courant demande          */
#define LOOP_I_LSB_MA     ((LOOP_VREF_V / (float)LOOP_DAC_STEPS / LOOP_RS_OHM) * 1000.0f)

/* Niveaux de defaut (NAMUR NE43 : < 3,6 mA ou > 21 mA = defaut capteur). */
#define LOOP_I_FAULT_LO_MA 3.50f
#define LOOP_I_FAULT_HI_MA 21.50f

typedef enum
{
  LOOP_FAULT_NONE = 0,   /* fonctionnement normal                        */
  LOOP_FAULT_OPEN,       /* rupture de fil : 0 mA                        */
  LOOP_FAULT_LO,         /* defaut bas  : LOOP_I_FAULT_LO_MA             */
  LOOP_FAULT_HI          /* defaut haut : LOOP_I_FAULT_HI_MA             */
} LOOP_Fault_t;

typedef enum
{
  LOOP_OK = 0,
  LOOP_ERR_CH,           /* numero de voie invalide                      */
  LOOP_ERR_RANGE,        /* valeur hors plage (courant, pression, echelle) */
  LOOP_ERR_SPI,          /* echec de transfert SPI                       */
  LOOP_ERR_CAL           /* points de calibration inutilisables          */
} LOOP_Status_t;

/* --- Fonctions pures (sans acces materiel), testables sur PC ------------- */
uint16_t LOOP_CurrentToCode(float i_raw_ma);                 /* mA ideal -> code DAC (borne) */
float    LOOP_PressureToCurrent(float bar, float fs_bar);    /* 4 + 16 * bar / fs            */
float    LOOP_CurrentToPressure(float ma,  float fs_bar);
float    LOOP_ApplyCal(float i_target_ma, float a, float b); /* courant brut a commander     */

/* --- Pilotage ------------------------------------------------------------ */
void          LOOP_Init(void);   /* apres SETTINGS_Load() : SPI3, CS, voies a 4 mA */

LOOP_Status_t LOOP_SetCurrent(uint8_t ch, float ma);         /* ch = 1..3, courant vise (corrige) */
LOOP_Status_t LOOP_SetPressure(uint8_t ch, float bar);
LOOP_Status_t LOOP_SetFullScale(uint8_t ch, float fs_bar);   /* memorise en flash                 */
LOOP_Status_t LOOP_SetFault(uint8_t ch, LOOP_Fault_t f);

float         LOOP_GetCurrent(uint8_t ch);   /* courant vise actuel (defaut compris) */
float         LOOP_GetPressure(uint8_t ch);  /* pression du dernier ordre            */
float         LOOP_GetFullScale(uint8_t ch);
LOOP_Fault_t  LOOP_GetFault(uint8_t ch);
float         LOOP_GetCalGain(uint8_t ch);
float         LOOP_GetCalOffset(uint8_t ch);

/* --- Calibration (courant mesure au multimetre) --------------------------
 * Mesure = a * brut + b. Le brut est commande sans correction, puis on saisit
 * ce que le multimetre indique. */
LOOP_Status_t LOOP_CalSetRaw(uint8_t ch, float raw_ma);      /* sortie brute, sans correction */
LOOP_Status_t LOOP_CalPoint(uint8_t ch, bool high, float measured_ma);   /* 2 points : bas puis haut */
LOOP_Status_t LOOP_CalOffset(uint8_t ch, float measured_ma); /* 1 point : ajuste b seul         */
LOOP_Status_t LOOP_CalClear(uint8_t ch);                     /* a = 1, b = 0                    */

#endif /* LOOP420_H */
