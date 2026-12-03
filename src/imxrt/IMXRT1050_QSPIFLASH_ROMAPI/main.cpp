/*
 * Copyright 2020 NXP
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "fsl_romapi.h"
#include "fsl_cache.h"

#include "pin_mux.h"
#include "clock_config.h"
#include "board.h"
#include "fsl_common.h"
#include "uart.h"
#include <FLASHPluginInterface.h>
#include <FLASHPluginConfig.h>

/*******************************************************************************
 * Definitions
 ******************************************************************************/
/* Scratch LUT slot used to run IP commands */
#define NOR_CMD_LUT_FOR_IP_CMD    1U
/* Upper bound for the erase/program busy polling loop */
#define FLASH_BUSY_POLL_LIMIT     2000000U
/* Status register bit 0: WIP (write in progress) */
#define FLASH_STATUS_BUSY         0x01U

/*******************************************************************************
 * Prototypes
 ******************************************************************************/
/* Get FlexSPI NOR Configuration Block */
void FLEXSPI_NorFlash_GetConfig(flexspi_nor_config_t *config);
void error_trap(void);
static status_t flexspi_nor_erase_block(uint32_t address);

#pragma region Functions from the SDK
/*******************************************************************************
 * Variables
 ******************************************************************************/

/*! @brief FLEXSPI NOR flash driver Structure */
static flexspi_nor_config_t norConfig;


/*******************************************************************************
 * Code
 ******************************************************************************/
/* Get FLEXSPI NOR Configuration Block */
void FLEXSPI_NorFlash_GetConfig(flexspi_nor_config_t *config)
{
    config->memConfig.tag              = FLEXSPI_CFG_BLK_TAG;
    config->memConfig.version          = FLEXSPI_CFG_BLK_VERSION;
    config->memConfig.readSampleClkSrc = kFLEXSPIReadSampleClk_LoopbackFromSckPad;
    config->memConfig.serialClkFreq = kFLEXSPISerialClk_100MHz; /* Serial Flash Frequencey.See System Boot Chapter for more details */
    config->memConfig.lutCustomSeqEnable = false;
    config->memConfig.sflashA1Size       = FLASH_SIZE;
    config->memConfig.csHoldTime         = 3U;                       /* Data hold time, default value: 3 */
    config->memConfig.csSetupTime        = 3U;                       /* Date setup time, default value: 3 */
    config->memConfig.deviceType     = kFLEXSPIDeviceType_SerialNOR; /* Flash device type default type: Serial NOR */
    /* Always enable Safe configuration Frequency */
    config->memConfig.controllerMiscOption = FSL_ROM_FLEXSPI_BITMASK(kFLEXSPIMiscOffset_SafeConfigFreqEnable);
    config->memConfig.sflashPadType = kSerialFlash_4Pads; /* Pad Type: 1 - Single, 2 - Dual, 4 - Quad, 8 - Octal */
    config->pageSize                = FLASH_PAGE_SIZE;
    config->sectorSize              = FLASH_SECTOR_SIZE;
    config->blockSize               = FLASH_BLOCK_SIZE;
    config->isUniformBlockSize      = false;
    config->ipcmdSerialClkFreq      = kFLEXSPISerialClk_50MHz; /* Clock frequency for IP command */

    // QSPI Read
    config->memConfig.lookupTable[NOR_CMD_LUT_SEQ_IDX_READ] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0xEB, RADDR_SDR, FLEXSPI_4PAD, 24);
    config->memConfig.lookupTable[NOR_CMD_LUT_SEQ_IDX_READ + 1] = FSL_ROM_FLEXSPI_LUT_SEQ(DUMMY_SDR, FLEXSPI_4PAD, 6, READ_SDR, FLEXSPI_4PAD, 4);
    // Read Status
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_READSTATUS] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0x05, READ_SDR, FLEXSPI_1PAD, 4);
    // Write Enable
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_WRITEENABLE] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0x06, STOP, FLEXSPI_1PAD, 0);
    // Erase Sector
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_ERASESECTOR] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0x20, RADDR_SDR, FLEXSPI_1PAD, 24);
    // Erase Block 64KB
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_ERASEBLOCK] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0xD8, RADDR_SDR, FLEXSPI_1PAD, 24);
    // Page Program
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_PAGEPROGRAM] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0x02, RADDR_SDR, FLEXSPI_1PAD, 24);
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_PAGEPROGRAM + 1] = FSL_ROM_FLEXSPI_LUT_SEQ(WRITE_SDR, FLEXSPI_1PAD, 0x04, STOP, FLEXSPI_1PAD, 0);
    // Erase Chip
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_CHIPERASE] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0x60, STOP, FLEXSPI_1PAD, 0);
    // Dummy
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_EXIT_NOCMD] = 0;
    // Write Status Reg
    config->memConfig.lookupTable[4 * NOR_CMD_LUT_SEQ_IDX_READSTATUS_XPI] = FSL_ROM_FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0x01, WRITE_SDR, FLEXSPI_1PAD, 8);
}

/*
 * The RT1050 boot ROM does not expose a block-erase API
 * (FSL_ROM_FLEXSPINOR_API_HAS_FEATURE_ERASE_BLOCK == 0), so
 * ROM_FLEXSPI_NorFlash_Erase() always erases 4 KB sectors.  For a large image
 * this dominates the programming time.  Run the 64 KB block-erase sequence
 * (0xD8, already present in the LUT at NOR_CMD_LUT_SEQ_IDX_ERASEBLOCK) through
 * the ROM's generic command interface instead.
 */
static status_t flexspi_nor_update_ip_lut(uint32_t seqId)
{
	return ROM_FLEXSPI_NorFlash_UpdateLut(FlexSpiInstance,
	                                      NOR_CMD_LUT_FOR_IP_CMD,
	                                      &norConfig.memConfig.lookupTable[4U * seqId],
	                                      1U);
}

static status_t flexspi_nor_run_ip_command(uint32_t address, uint32_t *rxBuffer, uint32_t rxSize)
{
	flexspi_xfer_t xfer;

	memset(&xfer, 0, sizeof(xfer));
	xfer.operation  = (rxBuffer != NULL) ? kFLEXSPIOperation_Read
	                                     : kFLEXSPIOperation_Command;
	xfer.baseAddress = address;
	xfer.seqId       = NOR_CMD_LUT_FOR_IP_CMD;
	xfer.seqNum      = 1U;
	xfer.rxBuffer    = rxBuffer;
	xfer.rxSize      = rxSize;

	return ROM_FLEXSPI_NorFlash_CommandXfer(FlexSpiInstance, &xfer);
}

static status_t flexspi_nor_write_enable(void)
{
	status_t status = flexspi_nor_update_ip_lut(NOR_CMD_LUT_SEQ_IDX_WRITEENABLE);
	if (status != kStatus_Success)
		return status;

	return flexspi_nor_run_ip_command(0U, NULL, 0U);
}

static status_t flexspi_nor_wait_ready(void)
{
	uint32_t timeout  = FLASH_BUSY_POLL_LIMIT;
	uint32_t statusReg = 0U;
	status_t status = flexspi_nor_update_ip_lut(NOR_CMD_LUT_SEQ_IDX_READSTATUS);
	if (status != kStatus_Success)
		return status;

	while (timeout--)
	{
		status = flexspi_nor_run_ip_command(0U, &statusReg, sizeof(statusReg));
		if (status != kStatus_Success)
			return status;

		if ((statusReg & FLASH_STATUS_BUSY) == 0U)
			return kStatus_Success;
	}

	return kStatus_Timeout;
}

static status_t flexspi_nor_erase_block(uint32_t address)
{
	status_t status = flexspi_nor_wait_ready();
	if (status != kStatus_Success)
		return status;

	status = flexspi_nor_write_enable();
	if (status != kStatus_Success)
		return status;

	status = flexspi_nor_update_ip_lut(NOR_CMD_LUT_SEQ_IDX_ERASEBLOCK);
	if (status != kStatus_Success)
		return status;

	status = flexspi_nor_run_ip_command(address, NULL, 0U);
	if (status != kStatus_Success)
		return status;

	return flexspi_nor_wait_ready();
}

void error_trap(void)
{
	debug_printfn("ERROR: TRAP");
	asm("bkpt 255");
}

#pragma endregion

FLASHBankInfo FLASHPlugin_Probe(unsigned base, unsigned size, unsigned width1, unsigned width2)
{
	FLASHBankInfo result = {
		.BaseAddress = base, 
		.BlockCount = norConfig.memConfig.sflashA1Size /  norConfig.sectorSize,
		.BlockSize = norConfig.sectorSize,
		.WriteBlockSize = MINIMUM_PROGRAMMED_BLOCK_SIZE
	};
	
	debug_printfn("ProbeBase=0x%08X", base);
	debug_printfn("ProbeSize=%u(%ukB)", size, size / 1024);
	debug_printfn("FlashSize=%lu(%lukB)", norConfig.memConfig.sflashA1Size, 
												norConfig.memConfig.sflashA1Size / 1024);
	debug_printfn("SectorSize=%lu", norConfig.sectorSize);
	debug_printfn("BlockCount=%u", result.BlockCount);

	if (norConfig.pageSize != MINIMUM_PROGRAMMED_BLOCK_SIZE)
		error_trap();
	
	return result;
}

WorkAreaInfo FLASHPlugin_FindWorkArea(void *endOfStack)
{
	InterruptEnabler enabler;
    
	WorkAreaInfo info = { .Address = endOfStack, .Size = 16384 };
	return info;
}

int FLASHPlugin_EraseSectors(unsigned firstSector, unsigned sectorCount)
{
	uint32_t address    = firstSector * norConfig.sectorSize;
	uint32_t endAddress = address + sectorCount * norConfig.sectorSize;
	unsigned blockErases = 0U;
	unsigned sectorErases = 0U;

	debug_printfn("Erase: sector=%u, count=%u, addr=0x%08lX",
		firstSector, sectorCount, address);

	while (address < endAddress)
	{
		status_t status;

		/* Use 64 KB block erase whenever the current address can be covered
		 * by a whole block; fall back to 4 KB sectors for the unaligned
		 * head/tail of the range. */
		if ((address % FLASH_BLOCK_SIZE) == 0U &&
		    (endAddress - address) >= FLASH_BLOCK_SIZE)
		{
			status = flexspi_nor_erase_block(address);
			address += FLASH_BLOCK_SIZE;
			blockErases++;
		}
		else
		{
			status = ROM_FLEXSPI_NorFlash_Erase(FlexSpiInstance, &norConfig,
			                                    address, norConfig.sectorSize);
			address += norConfig.sectorSize;
			sectorErases++;
		}

		if (status != kStatus_Success)
			error_trap();
	}

	ROM_FLEXSPI_NorFlash_ClearCache(FlexSpiInstance);

	debug_printfn("Erase done (%u x %luKB + %u x %luKB)",
	              blockErases, (unsigned long)(FLASH_BLOCK_SIZE / 1024U),
	              sectorErases, (unsigned long)(norConfig.sectorSize / 1024U));
	return sectorCount;
}

int FLASHPlugin_Unload()
{
    debug_printfn("FLASH Plugin Exit");
	return 0;
}

int FLASHPlugin_DoProgramSync(unsigned startOffset, const void *pData, int bytesToWrite)
{
	debug_printf("Program: offset=0x%08X, bytes=%d, ", startOffset, bytesToWrite);
	
	int sectors = bytesToWrite / FLASH_PAGE_SIZE;
	for (int i = 0; i < sectors; i++)
	{
		status_t status = ROM_FLEXSPI_NorFlash_ProgramPage(FlexSpiInstance,
			&norConfig,
			startOffset + i * FLASH_PAGE_SIZE,
			(const uint32_t *)((const char *)pData + i  * FLASH_PAGE_SIZE));
		
		if (status != kStatus_Success)
			return i * FLASH_PAGE_SIZE;
	}
	
	debug_printfn("Program done");
	return sectors * FLASH_PAGE_SIZE;
}

int main(void)
{
    // BOARD_ConfigMPU();
    BOARD_InitPins();
    BOARD_BootClockRUN();
    BOARD_InitDebugConsole();

    debug_printfn("\n *** Flash ROM API *** ");

    memset(&norConfig, 0, sizeof(flexspi_nor_config_t));

    FLEXSPI_NorFlash_GetConfig(&norConfig);
    status_t status = ROM_FLEXSPI_NorFlash_Init(FlexSpiInstance, &norConfig);
    if (status != kStatus_Success)
        error_trap();

    /* Perform software reset after initializing flexspi module */
    ROM_FLEXSPI_NorFlash_ClearCache(FlexSpiInstance);

    FLASHPlugin_InitDone();

#ifdef DEBUG
    TestFLASHProgramming(0x60000000, 0);
#endif

    asm("bkpt 255");

    return 0;
}
