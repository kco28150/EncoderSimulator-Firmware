/**
  ******************************************************************************
  * @file    loop420.c
  * @brief   Simulateur de 3 capteurs 4-20 mA 2 fils : un MCP4921 (DAC 12 bits,
  *          SPI) par voie, commande d'un etage tension-courant I = Vdac / Rs.
  *
  *   Trame MCP4921 (16 bits, MSB d'abord, CS bas pendant la trame) :
  *     b15 = 0 (DAC A)   b14 = 0 (Vref non bufferisee)   b13 = 1 (gain 1x)
  *     b12 = 1 (sortie active)   b11..b0 = code 12 bits
  *   La sortie est mise a jour au front montant du CS (LDAC a la masse).
  *
  *   SPI3 en polling depuis la boucle principale : une trame dure ~3 us a
  *   6,25 MHz et ne gene pas l'interruption TIM2 (generation A/B du codeur).
  ******************************************************************************
  */
#include "loop420.h"
#include "settings.h"
#include "main.h"

#define DAC_FRAME_CFG   0x3000u          /* b13 (GA = 1x) et b12 (SHDN = actif) */
#define SPI_TIMEOUT_MS  5u
#define CAL_MIN_SPAN_MA 8.0f             /* ecart mini entre les 2 points de calibration */
#define CAL_A_MIN       0.5f
#define CAL_A_MAX       1.5f
#define CAL_B_ABS_MAX   2.0f             /* mA */

#define CS_PORT         GPIOC
static const uint16_t k_cs_pin[LOOP_CH_COUNT] = { GPIO_PIN_6, GPIO_PIN_7, GPIO_PIN_8 };

static SPI_HandleTypeDef hspi3;

static float        s_i_target[LOOP_CH_COUNT];   /* courant vise (hors defaut)             */
static float        s_i_raw[LOOP_CH_COUNT];      /* dernier courant brut (ideal) ecrit      */
static LOOP_Fault_t s_fault[LOOP_CH_COUNT];
static bool         s_has_lo[LOOP_CH_COUNT];     /* point bas de calibration saisi          */
static float        s_lo_raw[LOOP_CH_COUNT];
static float        s_lo_meas[LOOP_CH_COUNT];

/* ========================================================================== */
/* Fonctions pures                                                            */
/* ========================================================================== */
/**
 * @brief  Convertit un courant ideal en code DAC, borne a 0 .. LOOP_I_MAX_MA.
 * @param  i_raw_ma  Courant brut en mA (avant correction de calibration).
 * @retval Code 0..4095, arrondi au plus proche.
 */
uint16_t LOOP_CurrentToCode(float i_raw_ma)
{
  const uint16_t code_max = (uint16_t)(LOOP_I_MAX_MA / LOOP_I_LSB_MA);
  if (!(i_raw_ma > 0.0f)) return 0u;                       /* inclut NaN */
  float c = i_raw_ma / LOOP_I_LSB_MA + 0.5f;
  if (c >= (float)code_max) return code_max;
  return (uint16_t)c;
}

/**
 * @brief  Pression -> courant : 4 mA a 0 bar, 20 mA a la pleine echelle.
 * @param  bar     Pression en bar.
 * @param  fs_bar  Pleine echelle du capteur simule (bar), > 0.
 * @retval Courant en mA.
 */
float LOOP_PressureToCurrent(float bar, float fs_bar)
{
  return 4.0f + 16.0f * bar / fs_bar;
}

/**
 * @brief  Courant -> pression (operation inverse de LOOP_PressureToCurrent).
 * @param  ma      Courant en mA.
 * @param  fs_bar  Pleine echelle (bar), > 0.
 * @retval Pression en bar.
 */
float LOOP_CurrentToPressure(float ma, float fs_bar)
{
  return (ma - 4.0f) * fs_bar / 16.0f;
}

/**
 * @brief  Courant brut a commander pour obtenir un courant mesure donne,
 *         sachant mesure = a * brut + b.
 * @param  i_target_ma  Courant que l'on veut obtenir (mA).
 * @param  a, b         Gain et offset (mA) de la voie.
 * @retval Courant brut (mA). a est suppose dans [0,5 ; 1,5] (verifie a la saisie).
 */
float LOOP_ApplyCal(float i_target_ma, float a, float b)
{
  return (i_target_ma - b) / a;
}

/* ========================================================================== */
/* Bas niveau                                                                 */
/* ========================================================================== */
/**
 * @brief  Envoie une trame de 16 bits au DAC d'une voie.
 * @param  idx   Index de voie 0..2.
 * @param  code  Code 12 bits.
 * @retval LOOP_OK ou LOOP_ERR_SPI.
 */
static LOOP_Status_t dac_write(uint8_t idx, uint16_t code)
{
  uint16_t frame = (uint16_t)(DAC_FRAME_CFG | (code & 0x0FFFu));
  uint8_t  tx[2] = { (uint8_t)(frame >> 8), (uint8_t)(frame & 0xFFu) };

  HAL_GPIO_WritePin(CS_PORT, k_cs_pin[idx], GPIO_PIN_RESET);
  HAL_StatusTypeDef st = HAL_SPI_Transmit(&hspi3, tx, 2u, SPI_TIMEOUT_MS);
  HAL_GPIO_WritePin(CS_PORT, k_cs_pin[idx], GPIO_PIN_SET);
  return (st == HAL_OK) ? LOOP_OK : LOOP_ERR_SPI;
}

/**
 * @brief  Courant demande a la voie (defaut compris), avant calibration.
 * @param  idx  Index de voie 0..2.
 * @retval Courant en mA.
 */
static float wanted_current(uint8_t idx)
{
  switch (s_fault[idx])
  {
    case LOOP_FAULT_OPEN: return 0.0f;
    case LOOP_FAULT_LO:   return LOOP_I_FAULT_LO_MA;
    case LOOP_FAULT_HI:   return LOOP_I_FAULT_HI_MA;
    default:              return s_i_target[idx];
  }
}

/**
 * @brief  Applique la calibration puis ecrit le DAC. Le courant demande en
 *         defaut OPEN (0 mA) est ecrit sans correction : code 0.
 * @param  idx  Index de voie 0..2.
 * @retval Statut SPI.
 */
static LOOP_Status_t output(uint8_t idx)
{
  float want = wanted_current(idx);
  float raw  = (s_fault[idx] == LOOP_FAULT_OPEN)
             ? 0.0f
             : LOOP_ApplyCal(want, g_set.loop_a[idx], g_set.loop_b[idx]);
  s_i_raw[idx] = raw;
  return dac_write(idx, LOOP_CurrentToCode(raw));
}

/**
 * @brief  Convertit un numero de voie (1..3) en index (0..2).
 * @param  ch   Numero de voie.
 * @param  idx  Recoit l'index.
 * @retval false si le numero est invalide.
 */
static bool ch_to_idx(uint8_t ch, uint8_t *idx)
{
  if (ch < 1u || ch > LOOP_CH_COUNT) return false;
  *idx = (uint8_t)(ch - 1u);
  return true;
}

/* ========================================================================== */
/* API                                                                        */
/* ========================================================================== */
/**
 * @brief  Initialise SPI3 (PC10 SCK, PC12 MOSI, AF6), les 3 CS (PC6..PC8,
 *         niveau haut) puis met chaque voie a 4 mA (0 bar). A appeler apres
 *         SETTINGS_Load() (calibration et echelles lues dans g_set).
 *         MX_SPI3 n'existe pas dans le projet CubeMX : SPI3 est configure ici
 *         pour ne pas modifier les fichiers generes.
 */
void LOOP_Init(void)
{
  GPIO_InitTypeDef gi = {0};

  __HAL_RCC_GPIOC_CLK_ENABLE();
  __HAL_RCC_SPI3_CLK_ENABLE();

  /* CS a 1 avant de passer les broches en sortie : pas d'impulsion parasite */
  HAL_GPIO_WritePin(CS_PORT, GPIO_PIN_6 | GPIO_PIN_7 | GPIO_PIN_8, GPIO_PIN_SET);
  gi.Pin   = GPIO_PIN_6 | GPIO_PIN_7 | GPIO_PIN_8;
  gi.Mode  = GPIO_MODE_OUTPUT_PP;
  gi.Pull  = GPIO_NOPULL;
  gi.Speed = GPIO_SPEED_FREQ_HIGH;
  HAL_GPIO_Init(CS_PORT, &gi);

  gi.Pin       = GPIO_PIN_10 | GPIO_PIN_12;          /* SCK, MOSI */
  gi.Mode      = GPIO_MODE_AF_PP;
  gi.Pull      = GPIO_NOPULL;
  gi.Speed     = GPIO_SPEED_FREQ_HIGH;
  gi.Alternate = GPIO_AF6_SPI3;
  HAL_GPIO_Init(CS_PORT, &gi);

  hspi3.Instance               = SPI3;
  hspi3.Init.Mode              = SPI_MODE_MASTER;
  hspi3.Init.Direction         = SPI_DIRECTION_2LINES;
  hspi3.Init.DataSize          = SPI_DATASIZE_8BIT;
  hspi3.Init.CLKPolarity       = SPI_POLARITY_LOW;    /* mode 0 */
  hspi3.Init.CLKPhase          = SPI_PHASE_1EDGE;
  hspi3.Init.NSS               = SPI_NSS_SOFT;
  hspi3.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_8;   /* APB1 50 MHz / 8 = 6,25 MHz */
  hspi3.Init.FirstBit          = SPI_FIRSTBIT_MSB;
  hspi3.Init.TIMode            = SPI_TIMODE_DISABLE;
  hspi3.Init.CRCCalculation    = SPI_CRCCALCULATION_DISABLE;
  hspi3.Init.CRCPolynomial     = 10;
  if (HAL_SPI_Init(&hspi3) != HAL_OK) Error_Handler();

  for (uint8_t i = 0; i < LOOP_CH_COUNT; i++)
  {
    s_fault[i]  = LOOP_FAULT_NONE;
    s_has_lo[i] = false;
    s_i_target[i] = 4.0f;
    (void)output(i);
  }
}

/**
 * @brief  Fixe le courant vise d'une voie (calibration appliquee).
 *         Annule un defaut en cours.
 * @param  ch  Voie 1..3.
 * @param  ma  Courant en mA, 0 .. LOOP_I_MAX_MA.
 */
LOOP_Status_t LOOP_SetCurrent(uint8_t ch, float ma)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  if (!(ma >= 0.0f && ma <= LOOP_I_MAX_MA)) return LOOP_ERR_RANGE;
  s_i_target[i] = ma;
  s_fault[i]    = LOOP_FAULT_NONE;
  return output(i);
}

/**
 * @brief  Fixe la pression simulee d'une voie. Plage acceptee :
 *         -6,25 % .. +125 % de la pleine echelle (3 .. 24 mA, surplage compris).
 * @param  ch   Voie 1..3.
 * @param  bar  Pression en bar.
 */
LOOP_Status_t LOOP_SetPressure(uint8_t ch, float bar)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  float fs = g_set.loop_fs[i];
  if (!(bar >= -0.0625f * fs && bar <= 1.25f * fs)) return LOOP_ERR_RANGE;
  return LOOP_SetCurrent(ch, LOOP_PressureToCurrent(bar, fs));
}

/**
 * @brief  Change la pleine echelle (20 mA) d'une voie, memorisee en flash.
 *         Le courant de sortie reste inchange, la pression affichee suit.
 * @param  ch      Voie 1..3.
 * @param  fs_bar  1 .. 10000 bar.
 */
LOOP_Status_t LOOP_SetFullScale(uint8_t ch, float fs_bar)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  if (!(fs_bar >= 1.0f && fs_bar <= 10000.0f)) return LOOP_ERR_RANGE;
  g_set.loop_fs[i] = fs_bar;
  return LOOP_OK;
}

/**
 * @brief  Force un etat de defaut (rupture de fil, defaut bas, defaut haut)
 *         ou revient au fonctionnement normal (le courant vise est conserve).
 * @param  ch  Voie 1..3.
 * @param  f   Defaut.
 */
LOOP_Status_t LOOP_SetFault(uint8_t ch, LOOP_Fault_t f)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  if ((unsigned)f > (unsigned)LOOP_FAULT_HI) return LOOP_ERR_RANGE;
  s_fault[i] = f;
  return output(i);
}

/** @brief Courant actuellement demande (defaut compris), 0 si voie invalide. */
float LOOP_GetCurrent(uint8_t ch)
{
  uint8_t i;
  return ch_to_idx(ch, &i) ? wanted_current(i) : 0.0f;
}

/** @brief Pression correspondant au courant demande, 0 si voie invalide. */
float LOOP_GetPressure(uint8_t ch)
{
  uint8_t i;
  return ch_to_idx(ch, &i) ? LOOP_CurrentToPressure(wanted_current(i), g_set.loop_fs[i]) : 0.0f;
}

/** @brief Pleine echelle de la voie (bar), 0 si voie invalide. */
float LOOP_GetFullScale(uint8_t ch)
{
  uint8_t i;
  return ch_to_idx(ch, &i) ? g_set.loop_fs[i] : 0.0f;
}

/** @brief Defaut en cours sur la voie. */
LOOP_Fault_t LOOP_GetFault(uint8_t ch)
{
  uint8_t i;
  return ch_to_idx(ch, &i) ? s_fault[i] : LOOP_FAULT_NONE;
}

/** @brief Gain de calibration de la voie (1,0 si non calibree). */
float LOOP_GetCalGain(uint8_t ch)
{
  uint8_t i;
  return ch_to_idx(ch, &i) ? g_set.loop_a[i] : 1.0f;
}

/** @brief Offset de calibration de la voie en mA (0 si non calibree). */
float LOOP_GetCalOffset(uint8_t ch)
{
  uint8_t i;
  return ch_to_idx(ch, &i) ? g_set.loop_b[i] : 0.0f;
}

/**
 * @brief  Ecrit un courant brut, sans correction de calibration (etape
 *         prealable a LOOP_CalPoint / LOOP_CalOffset). Le courant vise n'est
 *         pas modifie : un nouvel ordre normal reprend la main.
 * @param  ch      Voie 1..3.
 * @param  raw_ma  Courant brut, 0 .. LOOP_I_MAX_MA.
 */
LOOP_Status_t LOOP_CalSetRaw(uint8_t ch, float raw_ma)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  if (!(raw_ma >= 0.0f && raw_ma <= LOOP_I_MAX_MA)) return LOOP_ERR_RANGE;
  s_i_raw[i] = raw_ma;
  return dac_write(i, LOOP_CurrentToCode(raw_ma));
}

/**
 * @brief  Enregistre un point de calibration a 2 points : le courant brut
 *         ecrit en dernier et la valeur lue au multimetre. Le point haut
 *         calcule a et b (ecart mini 8 mA avec le point bas) et applique.
 * @param  ch           Voie 1..3.
 * @param  high         false = point bas (ex. 4 mA), true = point haut (ex. 20 mA).
 * @param  measured_ma  Courant mesure (mA).
 */
LOOP_Status_t LOOP_CalPoint(uint8_t ch, bool high, float measured_ma)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  if (!(measured_ma >= 0.0f && measured_ma <= 30.0f)) return LOOP_ERR_RANGE;

  if (!high)
  {
    s_lo_raw[i]  = s_i_raw[i];
    s_lo_meas[i] = measured_ma;
    s_has_lo[i]  = true;
    return LOOP_OK;
  }

  if (!s_has_lo[i]) return LOOP_ERR_CAL;
  float span = s_i_raw[i] - s_lo_raw[i];
  if (!(span >= CAL_MIN_SPAN_MA)) return LOOP_ERR_CAL;
  float a = (measured_ma - s_lo_meas[i]) / span;
  float b = s_lo_meas[i] - a * s_lo_raw[i];
  if (!(a >= CAL_A_MIN && a <= CAL_A_MAX && b >= -CAL_B_ABS_MAX && b <= CAL_B_ABS_MAX))
    return LOOP_ERR_CAL;

  g_set.loop_a[i] = a;
  g_set.loop_b[i] = b;
  s_has_lo[i] = false;
  return output(i);
}

/**
 * @brief  Calibration a 1 point : ajuste l'offset b seul (gain inchange) pour
 *         que le dernier courant brut ecrit donne la valeur mesuree.
 * @param  ch           Voie 1..3.
 * @param  measured_ma  Courant mesure (mA).
 */
LOOP_Status_t LOOP_CalOffset(uint8_t ch, float measured_ma)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  if (!(measured_ma >= 0.0f && measured_ma <= 30.0f)) return LOOP_ERR_RANGE;
  float b = measured_ma - g_set.loop_a[i] * s_i_raw[i];
  if (!(b >= -CAL_B_ABS_MAX && b <= CAL_B_ABS_MAX)) return LOOP_ERR_CAL;
  g_set.loop_b[i] = b;
  return output(i);
}

/**
 * @brief  Efface la calibration de la voie (a = 1, b = 0).
 * @param  ch  Voie 1..3.
 */
LOOP_Status_t LOOP_CalClear(uint8_t ch)
{
  uint8_t i;
  if (!ch_to_idx(ch, &i)) return LOOP_ERR_CH;
  g_set.loop_a[i] = 1.0f;
  g_set.loop_b[i] = 0.0f;
  s_has_lo[i] = false;
  return output(i);
}
