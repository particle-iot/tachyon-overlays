// CamX sensor plugin for the Sony IMX219 on Tachyon.
//
// No chi-cdk drop ships an IMX219 plugin, so this one is written here. Its
// shape follows chi-cdk's oem/qcom/sensor/imx519/imx519_sensor.cpp (the same
// three entry points, the same group-hold wrapping); what differs is the
// sensor's register model, taken from the mainline Linux imx219 driver:
//
//   analogue gain  0x0157, 8 bit,  code = 256 - 256/gain, 0..232 (1x..10.67x)
//   digital gain   0x0158, 16 bit, 8.8 fixed point, 0x0100..0x0FFF
//   exposure       0x015A, 16 bit, lines
//   frame length   0x0160, 16 bit, lines
//
// The 8-bit analogue gain is the reason a generic plugin will not do: the
// usual SMIA layout writes gain as a high/low byte pair, which here would put
// the low byte on 0x0158 - the digital gain - and leave 0x0157 at zero.
//
// Addresses are read from SensorExposureRegInfo (filled by CamX from the
// sensor XML), not hard-coded, so this must be built against the chi-cdk
// headers of the CamX it runs under; build-assets.sh asserts the offsets.

#include "camxsensordriverapi.h"

#ifdef __cplusplus
extern "C"
{
#endif

static const UINT   IMX219MaxAnalogRegGain   = 232;
static const DOUBLE IMX219MinAnalogRealGain  = 1.0;
static const DOUBLE IMX219MaxAnalogRealGain  = 256.0 / (256.0 - IMX219MaxAnalogRegGain);
static const UINT   IMX219MinDigitalRegGain  = 0x0100;
static const UINT   IMX219MaxDigitalRegGain  = 0x0FFF;
static const FLOAT  IMX219DigitalGainScale   = 256.0f;

static DOUBLE AnalogRegToReal(UINT reg)
{
    if (reg > IMX219MaxAnalogRegGain)
    {
        reg = IMX219MaxAnalogRegGain;
    }
    return 256.0 / (256.0 - reg);
}

static UINT AnalogRealToReg(DOUBLE gain)
{
    if (gain < IMX219MinAnalogRealGain)
    {
        gain = IMX219MinAnalogRealGain;
    }
    else if (gain > IMX219MaxAnalogRealGain)
    {
        gain = IMX219MaxAnalogRealGain;
    }
    UINT reg = static_cast<UINT>(256.0 - (256.0 / gain));
    return (reg > IMX219MaxAnalogRegGain) ? IMX219MaxAnalogRegGain : reg;
}

static UINT DigitalRealToReg(FLOAT totalGain, FLOAT analogGain)
{
    UINT reg = static_cast<UINT>((totalGain / analogGain) * IMX219DigitalGainScale);
    if (reg < IMX219MinDigitalRegGain)
    {
        reg = IMX219MinDigitalRegGain;
    }
    else if (reg > IMX219MaxDigitalRegGain)
    {
        reg = IMX219MaxDigitalRegGain;
    }
    return reg;
}

BOOL CalculateExposure(
    SensorExposureInfo*          pExposureInfo,
    SensorCalculateExposureData* pCalculateExposureData)
{
    if ((NULL == pExposureInfo) || (NULL == pCalculateExposureData))
    {
        return FALSE;
    }

    FLOAT totalGain = pCalculateExposureData->realGain;

    pExposureInfo->lineCount           = pCalculateExposureData->lineCount;
    pExposureInfo->analogRegisterGain  = AnalogRealToReg(totalGain);
    pExposureInfo->analogRealGain      = static_cast<FLOAT>(AnalogRegToReal(pExposureInfo->analogRegisterGain));
    pExposureInfo->digitalRegisterGain = DigitalRealToReg(totalGain, pExposureInfo->analogRealGain);
    pExposureInfo->digitalRealGain     = static_cast<FLOAT>(pExposureInfo->digitalRegisterGain) / IMX219DigitalGainScale;

    // Whatever the sensor cannot deliver (rounding, or beyond 10.67x * 16x)
    // is left to the ISP.
    pExposureInfo->ISPDigitalGain = totalGain / (pExposureInfo->analogRealGain * pExposureInfo->digitalRealGain);
    if (pExposureInfo->ISPDigitalGain < 1.0f)
    {
        pExposureInfo->ISPDigitalGain = 1.0f;
    }

    // No HDR on this sensor: mirror the long exposure into the short fields
    // so nothing downstream reads uninitialised values.
    pExposureInfo->shortRegisterGain = pExposureInfo->analogRegisterGain;
    pExposureInfo->shortLinecount    = pExposureInfo->lineCount;

    return TRUE;
}

static VOID AddWrite(RegSettingsInfo* pInfo, UINT16* pCount, UINT addr, UINT data,
                     I2CRegAddressDataType dataType)
{
    RegSetting* pReg   = &pInfo->regSetting[*pCount];
    pReg->registerAddr = addr;
    pReg->registerData = data;
    pReg->regAddrType  = I2CRegAddressDataTypeWord;
    pReg->regDataType  = dataType;
    pReg->operation    = IOOperationTypeWrite;
    pReg->delayUs      = 0;
    (*pCount)++;
}

static VOID AddCopy(RegSettingsInfo* pInfo, UINT16* pCount, const RegSetting* pSrc)
{
    RegSetting* pReg   = &pInfo->regSetting[*pCount];
    pReg->registerAddr = pSrc->registerAddr;
    pReg->registerData = pSrc->registerData;
    pReg->regAddrType  = pSrc->regAddrType;
    pReg->regDataType  = pSrc->regDataType;
    pReg->operation    = IOOperationTypeWrite;
    pReg->delayUs      = pSrc->delayUs;
    (*pCount)++;
}

BOOL FillExposureSettings(
    RegSettingsInfo*        pRegSettingsInfo,
    SensorFillExposureData* pExposureData)
{
    if ((NULL == pRegSettingsInfo) || (NULL == pExposureData) || (NULL == pExposureData->pRegInfo))
    {
        return FALSE;
    }

    const SensorExposureRegInfo* pRegInfo = pExposureData->pRegInfo;
    UINT16 count = 0;

    // Group hold on/off plus seven writes: well inside MAX_REG_SETTINGS
    // (50), and the hold lists are themselves capped at
    // MAX_GROUP_HOLD_REG_SETTINGS (10) each.
    for (UINT i = 0; i < pRegInfo->groupHoldOnSettings.regSettingCount; i++)
    {
        AddCopy(pRegSettingsInfo, &count, &pRegInfo->groupHoldOnSettings.regSetting[i]);
    }

    UINT fll = pExposureData->frameLengthLines;
    UINT cit = pExposureData->lineCount;
    UINT ag  = pExposureData->analogRegisterGain;
    UINT dg  = pExposureData->digitalRegisterGain;

    AddWrite(pRegSettingsInfo, &count, pRegInfo->frameLengthLinesAddr,      (fll >> 8) & 0xFF, I2CRegAddressDataTypeByte);
    AddWrite(pRegSettingsInfo, &count, pRegInfo->frameLengthLinesAddr + 1,  fll & 0xFF,        I2CRegAddressDataTypeByte);
    AddWrite(pRegSettingsInfo, &count, pRegInfo->coarseIntgTimeAddr,        (cit >> 8) & 0xFF, I2CRegAddressDataTypeByte);
    AddWrite(pRegSettingsInfo, &count, pRegInfo->coarseIntgTimeAddr + 1,    cit & 0xFF,        I2CRegAddressDataTypeByte);
    // Single byte: see the header comment.
    AddWrite(pRegSettingsInfo, &count, pRegInfo->globalAnalogGainAddr,      ag & 0xFF,         I2CRegAddressDataTypeByte);
    AddWrite(pRegSettingsInfo, &count, pRegInfo->GlobalDigitalGainAddr,     (dg >> 8) & 0xFF,  I2CRegAddressDataTypeByte);
    AddWrite(pRegSettingsInfo, &count, pRegInfo->GlobalDigitalGainAddr + 1, dg & 0xFF,         I2CRegAddressDataTypeByte);

    for (UINT i = 0; i < pRegInfo->groupHoldOffSettings.regSettingCount; i++)
    {
        AddCopy(pRegSettingsInfo, &count, &pRegInfo->groupHoldOffSettings.regSetting[i]);
    }

    pRegSettingsInfo->regSettingCount = count;
    return (count < MAX_REG_SETTINGS) ? TRUE : FALSE;
}

VOID ParseSensorMetaData(
    SensorMetaParseInfo* pMetaParseInfo)
{
    // The embedded data lines carry no temperature on this sensor.
    if (NULL != pMetaParseInfo)
    {
        pMetaParseInfo->temperatureInC = 0;
    }
}

VOID GetSensorLibraryAPIs(
    SensorLibraryAPI* pSensorLibraryAPI)
{
    pSensorLibraryAPI->majorVersion          = 1;
    pSensorLibraryAPI->minorVersion          = 0;
    pSensorLibraryAPI->pCalculateExposure    = CalculateExposure;
    pSensorLibraryAPI->pFillExposureSettings = FillExposureSettings;
    pSensorLibraryAPI->pParseSensorMetaData  = ParseSensorMetaData;
}

#ifdef __cplusplus
}
#endif
