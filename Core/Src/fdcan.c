/* USER CODE BEGIN Header */
/**
 ******************************************************************************
 * @file    fdcan.c
 * @brief   This file provides code for the configuration
 *          of the FDCAN instances.
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2023 STMicroelectronics.
 * All rights reserved.
 *
 * This software is licensed under terms that can be found in the LICENSE file
 * in the root directory of this software component.
 * If no LICENSE file comes with this software, it is provided AS-IS.
 *
 ******************************************************************************
 */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "fdcan.h"

/* USER CODE BEGIN 0 */

#include "eagletrt-api.h"

#include "can/bus/can-communications-api.h"
#include "can/router/can-communications-router-api.h"

#if FDCAN_PRIMARY_PERIPHERAL == 1
#define FDCAN_PRIMARY_HANDLE (&hfdcan1)
#define FDCAN_SECONDARY_HANDLE (&hfdcan2)
#elif FDCAN_PRIMARY_PERIPHERAL == 2
#define FDCAN_PRIMARY_HANDLE (&hfdcan2)
#define FDCAN_SECONDARY_HANDLE (&hfdcan1)
#else
#error "FDCAN_PRIMARY_PERIPHERAL must be 1 or 2"
#endif

/*!
 * \brief Network a peripheral is wired to (FDCAN_PRIMARY_PERIPHERAL).
 */
static enum CanCommunicationNetwork prv_fdcan_network(const FDCAN_HandleTypeDef *hfdcan) {
    return (hfdcan == FDCAN_PRIMARY_HANDLE) ? CAN_COMMUNICATION_NETWORK_PRIMARY : CAN_COMMUNICATION_NETWORK_SECONDARY;
}

/*!
 * \brief Bus-off events since boot, per network (primary, secondary).
 *
 * \details Written by the error-status interrupt, read by fdcan_get_bus_off_count.
 */
static volatile uint32_t prv_fdcan_bus_off_count[CAN_COMMUNICATION_NETWORK_COUNT];

/*!
 * \brief Set when a network's filter list didn't fit its StdFiltersNbr (.ioc).
 */
static bool prv_fdcan_filter_overflow;

/*!
 * \brief Age after which a frame still waiting in the Tx FIFO is dropped.
 *
 * \details With automatic retransmission a frame nobody acknowledges is
 *     retried forever and the FIFO behind it stops. Five periods of the
 *     fastest frame (control maps, 20 ms): by then a newer copy is queued,
 *     while a healthy frame leaves within about a millisecond.
 */
#define FDCAN_TX_MAX_AGE_MS (100U)

/*!
 * \brief Tx FIFO elements tracked (TXBRP has one bit per element, 32 at most).
 */
#define FDCAN_TX_ELEMENTS (32U)

/*!
 * \brief Transmit-side counters per network (primary, secondary), see fdcan_get_tx_diagnostics.
 */
struct FdcanTxCounters {
    uint32_t refused;                      /*!< Frames the Tx FIFO refused (full) since boot */
    uint32_t dropped;                      /*!< Frames dropped for being older than FDCAN_TX_MAX_AGE_MS */
    uint32_t restricted_exits;             /*!< Times restricted operation mode was left */
    uint32_t queued_at[FDCAN_TX_ELEMENTS]; /*!< HAL_GetTick() when each Tx FIFO element was filled */
};

/*!
 * \brief Cancel the pending frames older than FDCAN_TX_MAX_AGE_MS.
 *
 * \details A frame being transmitted is cancelled once its current attempt
 *     fails; the FIFO then moves on to the next one.
 *
 * \param hfdcan Peripheral.
 * \param tx Its counters.
 * \param now HAL_GetTick().
 */
static void prv_fdcan_drop_stale(FDCAN_HandleTypeDef *hfdcan, struct FdcanTxCounters *tx, uint32_t now) {
    const uint32_t pending = hfdcan->Instance->TXBRP;
    uint32_t stale = 0U;
    for (uint32_t i = 0U; i < FDCAN_TX_ELEMENTS; i++) {
        // Unsigned difference: correct across the tick wrapping.
        if ((pending & (1UL << i)) != 0U && (now - tx->queued_at[i]) >= FDCAN_TX_MAX_AGE_MS) {
            stale |= 1UL << i;
        }
    }
    // Already-cancelled requests stay in TXBRP until their attempt ends: count each frame once.
    const uint32_t newly = stale & ~hfdcan->Instance->TXBCR;
    if (newly != 0U) {
        EAGLETRT_API_UNUSED(HAL_FDCAN_AbortTxRequest(hfdcan, newly));
        tx->dropped += (uint32_t)__builtin_popcount(newly);
    }
}

static struct FdcanTxCounters prv_fdcan_tx[CAN_COMMUNICATION_NETWORK_COUNT];

/*!
 * \brief Configure the acceptance filters and the notifications of one FDCAN.
 *
 * \details Only the identifiers the router asks for (for the network the
 *     peripheral is wired to) get through (one filter element per entry of
 *     can_communications_router_api_get_filters), everything else is
 *     rejected in hardware. Frames land in the RX FIFO the .ioc gives the
 *     peripheral elements (FDCAN1: FIFO 0, FDCAN2: FIFO 1), whichever
 *     network it carries. If the router has more entries than the .ioc
 *     gives StdFiltersNbr, the first ones are programmed (flashing traffic
 *     comes first, so the wheel can still be reflashed) and the POST fails.
 *     The bus-off notification lets HAL_FDCAN_ErrorStatusCallback restart
 *     the peripheral.
 *
 * \param hfdcan Peripheral to configure.
 */
static void prv_fdcan_config_rx(FDCAN_HandleTypeDef *hfdcan) {
    const bool fifo0 = hfdcan->Init.RxFifo0ElmtsNbr > 0U;
    const uint32_t fifo = fifo0 ? FDCAN_FILTER_TO_RXFIFO0 : FDCAN_FILTER_TO_RXFIFO1;
    const uint32_t notification = fifo0 ? FDCAN_IT_RX_FIFO0_NEW_MESSAGE : FDCAN_IT_RX_FIFO1_NEW_MESSAGE;
    size_t count = 0U;
    const struct CanCommunicationsRouterFilter *filters = can_communications_router_api_get_filters(prv_fdcan_network(hfdcan), &count);
    if (count > hfdcan->Init.StdFiltersNbr) {
        prv_fdcan_filter_overflow = true;
        count = hfdcan->Init.StdFiltersNbr;
    }

    for (size_t i = 0U; i < count; i++) {
        FDCAN_FilterTypeDef filter = {
            .IdType = FDCAN_STANDARD_ID,
            .FilterIndex = (uint32_t)i,
            .FilterType = FDCAN_FILTER_RANGE,
            .FilterConfig = fifo,
            .FilterID1 = filters[i].first_id,
            .FilterID2 = filters[i].last_id,
            .IsCalibrationMsg = 0,
            .RxBufferIndex = 0,
        };
        if (HAL_FDCAN_ConfigFilter(hfdcan, &filter) != HAL_OK) {
            Error_Handler();
        }
    }
    if (HAL_FDCAN_ConfigGlobalFilter(hfdcan, FDCAN_REJECT, FDCAN_REJECT, FDCAN_REJECT_REMOTE, FDCAN_REJECT_REMOTE) != HAL_OK) {
        Error_Handler();
    }
    if (HAL_FDCAN_ActivateNotification(hfdcan, notification | FDCAN_IT_BUS_OFF, 0) != HAL_OK) {
        Error_Handler();
    }
}

/*!
 * \brief Shared body of fdcan_send_primary and fdcan_send_secondary.
 *
 * \param hfdcan Peripheral to transmit on.
 * \param frame Frame to transmit.
 *
 * \retval CAN_COMMUNICATION_RC_OK if the frame was queued successfully.
 * \retval CAN_COMMUNICATION_RC_NULL_POINTER if \p frame is NULL.
 * \retval CAN_COMMUNICATION_RC_INVALID_LENGTH if the frame length exceeds 8 bytes.
 * \retval CAN_COMMUNICATION_RC_TRANSMISSION_ERROR if the HAL call failed.
 */
static enum CanCommunicationReturnCode prv_fdcan_send(FDCAN_HandleTypeDef *hfdcan, const struct CanCommunicationFrame *frame) {
    if (frame == NULL) {
        return CAN_COMMUNICATION_RC_NULL_POINTER;
    }
    if (frame->length > CAN_COMMUNICATIONS_FRAME_DATA_SIZE) {
        return CAN_COMMUNICATION_RC_INVALID_LENGTH;
    }

    FDCAN_TxHeaderTypeDef header = {
        .Identifier = frame->id,
        .IdType = FDCAN_STANDARD_ID,
        .TxFrameType = FDCAN_DATA_FRAME,
        .DataLength = frame->length,
        .ErrorStateIndicator = FDCAN_ESI_ACTIVE,
        .BitRateSwitch = FDCAN_BRS_OFF,
        .FDFormat = FDCAN_CLASSIC_CAN,
        .TxEventFifoControl = FDCAN_STORE_TX_EVENTS,
        .MessageMarker = 0,
    };

    struct FdcanTxCounters *tx = &prv_fdcan_tx[prv_fdcan_network(hfdcan)];

    // Restricted operation mode (entered by the hardware on a message RAM
    // access failure) still receives and acknowledges, but never transmits.
    if (READ_BIT(hfdcan->Instance->CCCR, FDCAN_CCCR_ASM) != 0U) {
        CLEAR_BIT(hfdcan->Instance->CCCR, FDCAN_CCCR_ASM);
        tx->restricted_exits++;
    }

    // shortcut: stale frames are only looked for when a new one is sent; the wheel sends every 20 ms.
    const uint32_t now = HAL_GetTick();
    prv_fdcan_drop_stale(hfdcan, tx, now);

    if (HAL_FDCAN_AddMessageToTxFifoQ(hfdcan, &header, frame->data) != HAL_OK) {
        tx->refused++;
        return CAN_COMMUNICATION_RC_TRANSMISSION_ERROR;
    }
    tx->queued_at[__builtin_ctz(HAL_FDCAN_GetLatestTxFifoQRequestBuffer(hfdcan))] = now;
    return CAN_COMMUNICATION_RC_OK;
}

/* USER CODE END 0 */

FDCAN_HandleTypeDef hfdcan1;
FDCAN_HandleTypeDef hfdcan2;

/* FDCAN1 init function */
void MX_FDCAN1_Init(void) {

    /* USER CODE BEGIN FDCAN1_Init 0 */

    /* USER CODE END FDCAN1_Init 0 */

    /* USER CODE BEGIN FDCAN1_Init 1 */

    /* USER CODE END FDCAN1_Init 1 */
    hfdcan1.Instance = FDCAN1;
    hfdcan1.Init.FrameFormat = FDCAN_FRAME_CLASSIC;
    hfdcan1.Init.Mode = FDCAN_MODE_NORMAL;
    hfdcan1.Init.AutoRetransmission = ENABLE;
    hfdcan1.Init.TransmitPause = DISABLE;
    hfdcan1.Init.ProtocolException = DISABLE;
    hfdcan1.Init.NominalPrescaler = 1;
    hfdcan1.Init.NominalSyncJumpWidth = 4;
    hfdcan1.Init.NominalTimeSeg1 = 18;
    hfdcan1.Init.NominalTimeSeg2 = 5;
    hfdcan1.Init.DataPrescaler = 1;
    hfdcan1.Init.DataSyncJumpWidth = 1;
    hfdcan1.Init.DataTimeSeg1 = 1;
    hfdcan1.Init.DataTimeSeg2 = 1;
    hfdcan1.Init.MessageRAMOffset = 0;
    hfdcan1.Init.StdFiltersNbr = 64;
    hfdcan1.Init.ExtFiltersNbr = 0;
    hfdcan1.Init.RxFifo0ElmtsNbr = 64;
    hfdcan1.Init.RxFifo0ElmtSize = FDCAN_DATA_BYTES_8;
    hfdcan1.Init.RxFifo1ElmtsNbr = 0;
    hfdcan1.Init.RxFifo1ElmtSize = FDCAN_DATA_BYTES_8;
    hfdcan1.Init.RxBuffersNbr = 0;
    hfdcan1.Init.RxBufferSize = FDCAN_DATA_BYTES_8;
    hfdcan1.Init.TxEventsNbr = 32;
    hfdcan1.Init.TxBuffersNbr = 0;
    hfdcan1.Init.TxFifoQueueElmtsNbr = 32;
    hfdcan1.Init.TxFifoQueueMode = FDCAN_TX_FIFO_OPERATION;
    hfdcan1.Init.TxElmtSize = FDCAN_DATA_BYTES_8;
    if (HAL_FDCAN_Init(&hfdcan1) != HAL_OK) {
        Error_Handler();
    }
    /* USER CODE BEGIN FDCAN1_Init 2 */

    prv_fdcan_config_rx(&hfdcan1);

    /* USER CODE END FDCAN1_Init 2 */
}
/* FDCAN2 init function */
void MX_FDCAN2_Init(void) {

    /* USER CODE BEGIN FDCAN2_Init 0 */

    /* USER CODE END FDCAN2_Init 0 */

    /* USER CODE BEGIN FDCAN2_Init 1 */

    /* USER CODE END FDCAN2_Init 1 */
    hfdcan2.Instance = FDCAN2;
    hfdcan2.Init.FrameFormat = FDCAN_FRAME_CLASSIC;
    hfdcan2.Init.Mode = FDCAN_MODE_NORMAL;
    hfdcan2.Init.AutoRetransmission = ENABLE;
    hfdcan2.Init.TransmitPause = DISABLE;
    hfdcan2.Init.ProtocolException = DISABLE;
    hfdcan2.Init.NominalPrescaler = 1;
    hfdcan2.Init.NominalSyncJumpWidth = 4;
    hfdcan2.Init.NominalTimeSeg1 = 18;
    hfdcan2.Init.NominalTimeSeg2 = 5;
    hfdcan2.Init.DataPrescaler = 1;
    hfdcan2.Init.DataSyncJumpWidth = 1;
    hfdcan2.Init.DataTimeSeg1 = 1;
    hfdcan2.Init.DataTimeSeg2 = 1;
    hfdcan2.Init.MessageRAMOffset = 512;
    hfdcan2.Init.StdFiltersNbr = 64;
    hfdcan2.Init.ExtFiltersNbr = 0;
    hfdcan2.Init.RxFifo0ElmtsNbr = 0;
    hfdcan2.Init.RxFifo0ElmtSize = FDCAN_DATA_BYTES_8;
    hfdcan2.Init.RxFifo1ElmtsNbr = 64;
    hfdcan2.Init.RxFifo1ElmtSize = FDCAN_DATA_BYTES_8;
    hfdcan2.Init.RxBuffersNbr = 0;
    hfdcan2.Init.RxBufferSize = FDCAN_DATA_BYTES_8;
    hfdcan2.Init.TxEventsNbr = 32;
    hfdcan2.Init.TxBuffersNbr = 0;
    hfdcan2.Init.TxFifoQueueElmtsNbr = 32;
    hfdcan2.Init.TxFifoQueueMode = FDCAN_TX_FIFO_OPERATION;
    hfdcan2.Init.TxElmtSize = FDCAN_DATA_BYTES_8;
    if (HAL_FDCAN_Init(&hfdcan2) != HAL_OK) {
        Error_Handler();
    }
    /* USER CODE BEGIN FDCAN2_Init 2 */

    prv_fdcan_config_rx(&hfdcan2);

    /* USER CODE END FDCAN2_Init 2 */
}

static uint32_t HAL_RCC_FDCAN_CLK_ENABLED = 0;

void HAL_FDCAN_MspInit(FDCAN_HandleTypeDef *fdcanHandle) {

    GPIO_InitTypeDef GPIO_InitStruct = { 0 };
    RCC_PeriphCLKInitTypeDef PeriphClkInitStruct = { 0 };
    if (fdcanHandle->Instance == FDCAN1) {
        /* USER CODE BEGIN FDCAN1_MspInit 0 */

        /* USER CODE END FDCAN1_MspInit 0 */

        /** Initializes the peripherals clock
  */
        PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_FDCAN;
        PeriphClkInitStruct.FdcanClockSelection = RCC_FDCANCLKSOURCE_HSE;
        if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct) != HAL_OK) {
            Error_Handler();
        }

        /* FDCAN1 clock enable */
        HAL_RCC_FDCAN_CLK_ENABLED++;
        if (HAL_RCC_FDCAN_CLK_ENABLED == 1) {
            __HAL_RCC_FDCAN_CLK_ENABLE();
        }

        __HAL_RCC_GPIOA_CLK_ENABLE();
        /**FDCAN1 GPIO Configuration
    PA11     ------> FDCAN1_RX
    PA12     ------> FDCAN1_TX
    */
        GPIO_InitStruct.Pin = GPIO_PIN_11 | GPIO_PIN_12;
        GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
        GPIO_InitStruct.Pull = GPIO_NOPULL;
        GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
        GPIO_InitStruct.Alternate = GPIO_AF9_FDCAN1;
        HAL_GPIO_Init(GPIOA, &GPIO_InitStruct);

        /* FDCAN1 interrupt Init */
        HAL_NVIC_SetPriority(FDCAN1_IT0_IRQn, 0, 0);
        HAL_NVIC_EnableIRQ(FDCAN1_IT0_IRQn);
        HAL_NVIC_SetPriority(FDCAN1_IT1_IRQn, 0, 0);
        HAL_NVIC_EnableIRQ(FDCAN1_IT1_IRQn);
        /* USER CODE BEGIN FDCAN1_MspInit 1 */

        /* USER CODE END FDCAN1_MspInit 1 */
    } else if (fdcanHandle->Instance == FDCAN2) {
        /* USER CODE BEGIN FDCAN2_MspInit 0 */

        /* USER CODE END FDCAN2_MspInit 0 */

        /** Initializes the peripherals clock
  */
        PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_FDCAN;
        PeriphClkInitStruct.FdcanClockSelection = RCC_FDCANCLKSOURCE_HSE;
        if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct) != HAL_OK) {
            Error_Handler();
        }

        /* FDCAN2 clock enable */
        HAL_RCC_FDCAN_CLK_ENABLED++;
        if (HAL_RCC_FDCAN_CLK_ENABLED == 1) {
            __HAL_RCC_FDCAN_CLK_ENABLE();
        }

        __HAL_RCC_GPIOB_CLK_ENABLE();
        /**FDCAN2 GPIO Configuration
    PB12     ------> FDCAN2_RX
    PB13     ------> FDCAN2_TX
    */
        GPIO_InitStruct.Pin = GPIO_PIN_12 | GPIO_PIN_13;
        GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
        GPIO_InitStruct.Pull = GPIO_NOPULL;
        GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
        GPIO_InitStruct.Alternate = GPIO_AF9_FDCAN2;
        HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);

        /* FDCAN2 interrupt Init */
        HAL_NVIC_SetPriority(FDCAN2_IT0_IRQn, 0, 0);
        HAL_NVIC_EnableIRQ(FDCAN2_IT0_IRQn);
        HAL_NVIC_SetPriority(FDCAN2_IT1_IRQn, 0, 0);
        HAL_NVIC_EnableIRQ(FDCAN2_IT1_IRQn);
        /* USER CODE BEGIN FDCAN2_MspInit 1 */

        /* USER CODE END FDCAN2_MspInit 1 */
    }
}

void HAL_FDCAN_MspDeInit(FDCAN_HandleTypeDef *fdcanHandle) {

    if (fdcanHandle->Instance == FDCAN1) {
        /* USER CODE BEGIN FDCAN1_MspDeInit 0 */

        /* USER CODE END FDCAN1_MspDeInit 0 */
        /* Peripheral clock disable */
        HAL_RCC_FDCAN_CLK_ENABLED--;
        if (HAL_RCC_FDCAN_CLK_ENABLED == 0) {
            __HAL_RCC_FDCAN_CLK_DISABLE();
        }

        /**FDCAN1 GPIO Configuration
    PA11     ------> FDCAN1_RX
    PA12     ------> FDCAN1_TX
    */
        HAL_GPIO_DeInit(GPIOA, GPIO_PIN_11 | GPIO_PIN_12);

        /* FDCAN1 interrupt Deinit */
        HAL_NVIC_DisableIRQ(FDCAN1_IT0_IRQn);
        HAL_NVIC_DisableIRQ(FDCAN1_IT1_IRQn);
        /* USER CODE BEGIN FDCAN1_MspDeInit 1 */

        /* USER CODE END FDCAN1_MspDeInit 1 */
    } else if (fdcanHandle->Instance == FDCAN2) {
        /* USER CODE BEGIN FDCAN2_MspDeInit 0 */

        /* USER CODE END FDCAN2_MspDeInit 0 */
        /* Peripheral clock disable */
        HAL_RCC_FDCAN_CLK_ENABLED--;
        if (HAL_RCC_FDCAN_CLK_ENABLED == 0) {
            __HAL_RCC_FDCAN_CLK_DISABLE();
        }

        /**FDCAN2 GPIO Configuration
    PB12     ------> FDCAN2_RX
    PB13     ------> FDCAN2_TX
    */
        HAL_GPIO_DeInit(GPIOB, GPIO_PIN_12 | GPIO_PIN_13);

        /* FDCAN2 interrupt Deinit */
        HAL_NVIC_DisableIRQ(FDCAN2_IT0_IRQn);
        HAL_NVIC_DisableIRQ(FDCAN2_IT1_IRQn);
        /* USER CODE BEGIN FDCAN2_MspDeInit 1 */

        /* USER CODE END FDCAN2_MspDeInit 1 */
    }
}

/* USER CODE BEGIN 1 */

void fdcan_start(void) {
    if (HAL_FDCAN_Start(&hfdcan1) != HAL_OK) {
        Error_Handler();
    }
    if (HAL_FDCAN_Start(&hfdcan2) != HAL_OK) {
        Error_Handler();
    }
}

enum CanCommunicationReturnCode fdcan_send_primary(const struct CanCommunicationFrame *frame) {
    return prv_fdcan_send(FDCAN_PRIMARY_HANDLE, frame);
}

enum CanCommunicationReturnCode fdcan_send_secondary(const struct CanCommunicationFrame *frame) {
    return prv_fdcan_send(FDCAN_SECONDARY_HANDLE, frame);
}

void HAL_FDCAN_RxFifo0Callback(FDCAN_HandleTypeDef *hfdcan, uint32_t RxFifo0ITs) {
    if ((RxFifo0ITs & FDCAN_IT_RX_FIFO0_NEW_MESSAGE) != RESET) {
        while (HAL_FDCAN_GetRxFifoFillLevel(hfdcan, FDCAN_RX_FIFO0) > 0U) {
            FDCAN_RxHeaderTypeDef header = { 0 };
            struct CanCommunicationFrame msg = { 0 };
            HAL_FDCAN_GetRxMessage(hfdcan, FDCAN_RX_FIFO0, &header, msg.data);
            msg.id = header.Identifier;
            msg.length = (uint8_t)EAGLETRT_API_MIN(header.DataLength, CAN_COMMUNICATIONS_FRAME_DATA_SIZE);
            can_communications_api_add_to_rx_buffer(prv_fdcan_network(hfdcan), &msg);
        }
    }
}

void HAL_FDCAN_RxFifo1Callback(FDCAN_HandleTypeDef *hfdcan, uint32_t RxFifo1ITs) {
    if ((RxFifo1ITs & FDCAN_IT_RX_FIFO1_NEW_MESSAGE) != RESET) {
        while (HAL_FDCAN_GetRxFifoFillLevel(hfdcan, FDCAN_RX_FIFO1) > 0U) {
            FDCAN_RxHeaderTypeDef header = { 0 };
            struct CanCommunicationFrame msg = { 0 };
            HAL_FDCAN_GetRxMessage(hfdcan, FDCAN_RX_FIFO1, &header, msg.data);
            msg.id = header.Identifier;
            msg.length = (uint8_t)EAGLETRT_API_MIN(header.DataLength, CAN_COMMUNICATIONS_FRAME_DATA_SIZE);
            can_communications_api_add_to_rx_buffer(prv_fdcan_network(hfdcan), &msg);
        }
    }
}

/*!
 * \brief Restart a peripheral that went bus-off.
 *
 * \details After 256 transmit errors (a loose connector corrupting frames,
 *     a bus shorted for a while) the FDCAN goes bus-off and sets CCCR.INIT:
 *     it stops sending and receiving until software clears INIT, after
 *     which it rejoins once it has seen 129 x 11 recessive bits (~1.4 ms at
 *     1 Mbit/s). Without this the wheel stayed off the bus until a power
 *     cycle. The interrupt fires on every change of PSR.BO, so only the
 *     entry into bus-off is acted upon.
 */
void HAL_FDCAN_ErrorStatusCallback(FDCAN_HandleTypeDef *hfdcan, uint32_t ErrorStatusITs) {
    if ((ErrorStatusITs & FDCAN_IR_BO) == 0U || (hfdcan->Instance->PSR & FDCAN_PSR_BO) == 0U) {
        return;
    }
    prv_fdcan_bus_off_count[prv_fdcan_network(hfdcan)]++;
    CLEAR_BIT(hfdcan->Instance->CCCR, FDCAN_CCCR_INIT);
}

uint32_t fdcan_get_bus_off_count(enum CanCommunicationNetwork network) {
    return prv_fdcan_bus_off_count[(network == CAN_COMMUNICATION_NETWORK_PRIMARY) ? 0U : 1U];
}

bool fdcan_filters_overflow(void) {
    return prv_fdcan_filter_overflow;
}

void fdcan_get_tx_diagnostics(enum CanCommunicationNetwork network, struct FdcanTxDiagnostics *diagnostics) {
    if (diagnostics == NULL) {
        return;
    }
    const uint32_t index = (network == CAN_COMMUNICATION_NETWORK_PRIMARY) ? 0U : 1U;
    const FDCAN_HandleTypeDef *handle = (index == 0U) ? FDCAN_PRIMARY_HANDLE : FDCAN_SECONDARY_HANDLE;
    const FDCAN_GlobalTypeDef *instance = handle->Instance;
    const uint32_t ecr = instance->ECR;
    const uint32_t psr = instance->PSR;
    *diagnostics = (struct FdcanTxDiagnostics){
        .transmit_errors = (ecr & FDCAN_ECR_TEC_Msk) >> FDCAN_ECR_TEC_Pos,
        .receive_errors = (ecr & FDCAN_ECR_REC_Msk) >> FDCAN_ECR_REC_Pos,
        .last_error_code = (psr & FDCAN_PSR_LEC_Msk) >> FDCAN_PSR_LEC_Pos,
        .error_passive = (psr & FDCAN_PSR_EP_Msk) != 0U,
        .bus_off = (psr & FDCAN_PSR_BO_Msk) != 0U,
        .tx_fifo_free = (instance->TXFQS & FDCAN_TXFQS_TFFL_Msk) >> FDCAN_TXFQS_TFFL_Pos,
        .tx_fifo_size = handle->Init.TxFifoQueueElmtsNbr,
        .refused = prv_fdcan_tx[index].refused,
        .dropped = prv_fdcan_tx[index].dropped,
        .restricted_exits = prv_fdcan_tx[index].restricted_exits,
        .bus_offs = prv_fdcan_bus_off_count[index],
    };
}

/* USER CODE END 1 */
