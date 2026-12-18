"""Which chip a phone has, and whose, from what Android and its device tree say.

HackiOS boots on Qualcomm's chips (its kernel has their platform, its loader runs under their UEFI). MediaTek's are
recognised and dumped so that their port can start: their phones boot LK, not UEFI, and the HackiOS kernel has no
MediaTek platform yet (analyze.checklist says what is missing). Other makers' chips are named and turned away.
"""
from __future__ import annotations

import re

QUALCOMM, MEDIATEK = 'qualcomm', 'mediatek'
SUPPORTED = (QUALCOMM,)                  # what HackiOS boots today
RECOGNISED = (QUALCOMM, MEDIATEK)       # what OpenCore dumps and drafts a port for

# ro.board.platform / the tree's compatible -> SoC (Qualcomm's platform codenames, as Android's and Linux's trees name them)
PLATFORMS = {
    'msmnile': 'sm8150', 'kona': 'sm8250', 'lahaina': 'sm8350', 'taro': 'sm8450', 'cape': 'sm8475',
    'kalama': 'sm8550', 'pineapple': 'sm8650', 'cliffs': 'sm8635', 'sun': 'sm8750',
    'yupik': 'sm7325', 'lito': 'sm7250', 'atoll': 'sm7125', 'lagoon': 'sm6350', 'parrot': 'sm7450', 'crow': 'sm7550',
    'sm6150': 'sm6150', 'trinket': 'sm6125', 'bengal': 'sm6115', 'khaje': 'sm6225', 'blair': 'sm6375',
    'holi': 'sm4350', 'sdm845': 'sdm845', 'sdm710': 'sdm710', 'sdm670': 'sdm670', 'sdm660': 'sdm660',
    'sdm636': 'sdm636', 'msm8998': 'msm8998', 'msm8996': 'msm8996',
}
# qcom,msm-id's first cell -> SoC (Linux, drivers/soc/qcom/socinfo.c); only the ones checked against a phone or the table
MSM_IDS = {339: 'sm8150', 356: 'sm8250', 415: 'sm8350', 457: 'sm8450', 519: 'sm8550', 557: 'sm8650', 475: 'sm7325'}
NAMES = {
    'sm8150': 'Snapdragon 855/860', 'sm8250': 'Snapdragon 865/870', 'sm8350': 'Snapdragon 888',
    'sm8450': 'Snapdragon 8 Gen 1', 'sm8475': 'Snapdragon 8+ Gen 1', 'sm8550': 'Snapdragon 8 Gen 2',
    'sm8650': 'Snapdragon 8 Gen 3', 'sm8635': 'Snapdragon 8s Gen 3', 'sm8750': 'Snapdragon 8 Elite',
    'sm8845': 'Snapdragon 8 Gen 5',
    'sm7325': 'Snapdragon 778G', 'sm7350': 'Snapdragon 780G', 'sm7250': 'Snapdragon 765G', 'sm7225': 'Snapdragon 750G',
    'sm7125': 'Snapdragon 720G', 'sm7450': 'Snapdragon 7 Gen 1', 'sm7550': 'Snapdragon 7 Gen 3',
    'sm7150': 'Snapdragon 730/730G/732G', 'sm7435': 'Snapdragon 7s Gen 2', 'sm7475': 'Snapdragon 7+ Gen 2',
    'sm7675': 'Snapdragon 7+ Gen 3', 'sm6450': 'Snapdragon 6 Gen 1', 'sm4375': 'Snapdragon 4 Gen 1',
    'sm4450': 'Snapdragon 4 Gen 2', 'sm6115': 'Snapdragon 662',
    'sm6350': 'Snapdragon 690', 'sm6375': 'Snapdragon 695', 'sm6225': 'Snapdragon 680', 'sm6150': 'Snapdragon 675',
    'sm6125': 'Snapdragon 665', 'sm4350': 'Snapdragon 480',
    'sdm845': 'Snapdragon 845', 'sdm710': 'Snapdragon 710', 'sdm670': 'Snapdragon 670', 'sdm660': 'Snapdragon 660',
    'sdm636': 'Snapdragon 636', 'msm8998': 'Snapdragon 835', 'msm8996': 'Snapdragon 820/821',
    'mt6893': 'Dimensity 1200', 'mt6895': 'Dimensity 8100', 'mt6983': 'Dimensity 9000', 'mt6789': 'Helio G99',
    'mt6785': 'Helio G90T', 'mt6833': 'Dimensity 700', 'mt6877': 'Dimensity 900',
}
QCOM_NAME = re.compile(r'^(sm|sdm|msm|qcm|qcs|apq|sc|sa)\d{3,4}')
MTK_NAME = re.compile(r'^mt\d{4}')
# the chip's maker, by the words Android and the tree use for it
MAKERS = (
    (QUALCOMM, ('qti', 'qualcomm', 'qcom')),
    (MEDIATEK, ('mediatek', 'mtk')),
    ('samsung', ('samsung', 'exynos')),
    ('google', ('google', 'tensor')),
    ('unisoc', ('unisoc', 'spreadtrum', 'sprd')),
)


def vendor(props: dict[str, str], compatible: list[str]) -> str | None:
    """Whose chip it is: qualcomm, mediatek, samsung (Exynos), google (Tensor), unisoc, or None."""
    words = [props.get(k, '').lower() for k in ('ro.soc.manufacturer', 'ro.hardware', 'ro.board.platform',
                                                'ro.soc.model', 'ro.hardware.chipname')]
    words += [c.split(',', 1)[0].lower() for c in compatible]
    for name, marks in MAKERS:
        if any(w == m or w.startswith(m) for w in words for m in marks if w):
            return name
    if any(MTK_NAME.match(w) for w in words):
        return MEDIATEK
    if any(QCOM_NAME.match(w) for w in words):
        return QUALCOMM
    return None


def from_text(text: str, maker: str | None = QUALCOMM) -> str | None:
    text = (text or '').strip().lower().replace('-', '')
    match = (MTK_NAME if maker == MEDIATEK else QCOM_NAME).match(text)
    return match.group(0) if match else None


def identify(props: dict[str, str], compatible: list[str], msm_id: int | None) -> tuple[str | None, str]:
    """(soc, how it was told) or (None, why not)."""
    maker = vendor(props, compatible)
    if maker not in RECOGNISED:
        name = props.get('ro.soc.model') or props.get('ro.hardware') or 'unknown'
        return None, f'a {maker or "unknown"} chip ({name}): not one HackiOS knows'
    for key in ('ro.soc.model', 'ro.vendor.soc.model', 'ro.hardware.chipname'):
        soc = from_text(props.get(key, ''), maker)
        if soc:
            return soc, key
    if maker == QUALCOMM and msm_id in MSM_IDS:
        return MSM_IDS[msm_id], f'qcom,msm-id {msm_id}'
    for key in ('ro.board.platform', 'ro.vendor.qti.soc_name', 'ro.hardware'):
        value = props.get(key, '').lower()
        if maker == QUALCOMM and value in PLATFORMS:
            return PLATFORMS[value], f'{key} = {value}'
        if from_text(value, maker):
            return from_text(value, maker), key
    for entry in compatible:
        name = entry.split(',', 1)[-1].lower()
        if maker == QUALCOMM and name in PLATFORMS:
            return PLATFORMS[name], f'compatible {entry}'
        if from_text(name, maker):
            return from_text(name, maker), f'compatible {entry}'
    return None, f'a {maker} chip whose number was not found'


def is_qualcomm(props: dict[str, str], compatible: list[str]) -> bool:
    return vendor(props, compatible) == QUALCOMM


def family(soc: str | None) -> str:
    """Map a Qualcomm SoC identifier (sm7325, sm8550, sdm845, ...) to a portable Snapdragon family."""
    s = (soc or '').strip().lower()
    if s.startswith(('sm8', 'qcs8', 'qcm8')):
        return 'sm8xxx'
    if s.startswith(('sm7', 'qcs7', 'qcm7')):
        return 'sm7xxx'
    if s.startswith(('sm6', 'qcs6', 'qcm6')):
        return 'sm6xxx'
    if s.startswith('sm4'):
        return 'sm4xxx'
    if s.startswith(('sdm', 'msm')):
        return 'sdm8xx'
    return 'qcom-generic'
