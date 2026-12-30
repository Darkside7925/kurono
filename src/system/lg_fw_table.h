// this file is generated. it lists per pci device the pinned firmware files the
// KLD driver can request, with path, size and sha256.
#pragma once
#include <stdint.h>

#define LG_FW_TAG "20261019"
#define LG_FW_BASE2 "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/"
#define LG_FW_BASE "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/"
#define LG_FW_REGDB_TAG "master-2026-09-03"
#define LG_FW_LINUX "6.12.99"

struct LgFwBlob { const char* name; const char* path; uint32_t size; const char* sha256; };
struct LgFwDev { const char* family; uint16_t vendor, device, subvendor, subdevice; uint16_t first, count; };

static const LgFwBlob lg_fw_blobs[] = {
    { "iwlwifi-7260-17.ucode", "intel/iwlwifi/iwlwifi-7260-17.ucode", 1049340, "5d81a6003df0228a497ad27f916ba2c979614b4c439b0f45a5f2873dc0607fe8" }, // 0
    { "iwlwifi-3160-17.ucode", "intel/iwlwifi/iwlwifi-3160-17.ucode", 918268, "0e893c1ed74c3186047508e93442b2d71a07dd5fac00d9dbdb68f34407d7be14" }, // 1
    { "iwlwifi-7265D-29.ucode", "intel/iwlwifi/iwlwifi-7265D-29.ucode", 1036312, "c52bcaa0595f64d5fb32b7db3dd4b832ea7bf78f1037bcafc19d9c0f5c5c617e" }, // 2
    { "iwlwifi-3168-29.ucode", "intel/iwlwifi/iwlwifi-3168-29.ucode", 1036288, "3afae7bf4bb5fbb83a895ec7ad097b9fd20b7d8794f405c2823cbea5284e65c3" }, // 3
    { "iwlwifi-7265-17.ucode", "intel/iwlwifi/iwlwifi-7265-17.ucode", 1180412, "91f699308f102a9ed90217d813bfdb355464ece958a4f8ac96bba5e9d77fe870" }, // 4
    { "iwlwifi-8000C-36.ucode", "intel/iwlwifi/iwlwifi-8000C-36.ucode", 2425084, "479931721f5e168d69d67c297c11738acd75da390adb94f96030a1055f4cf57a" }, // 5
    { "iwlwifi-8265-36.ucode", "intel/iwlwifi/iwlwifi-8265-36.ucode", 2432528, "1336afcd028ed094d1fe33893c84c273bb5711be52970040344a75a12f276d56" }, // 6
    { "iwlwifi-9000-pu-b0-jf-b0-46.ucode", "intel/iwlwifi/iwlwifi-9000-pu-b0-jf-b0-46.ucode", 1519568, "9a0c5d938646942f9798e6212579c25771e4bb44301cd409b82abe361ca2c3e0" }, // 7
    { "iwlwifi-9260-th-b0-jf-b0-46.ucode", "intel/iwlwifi/iwlwifi-9260-th-b0-jf-b0-46.ucode", 1490508, "05f4c12514fddfd56fea660b3d2eb6b6e6f4a87a324d5d40464050312ddca911" }, // 8
    { "iwlwifi-Qu-b0-hr-b0-77.ucode", "intel/iwlwifi/iwlwifi-Qu-b0-hr-b0-77.ucode", 1406576, "df005896aafdf5eb9c427033781890a58c7ab97a8dc1e1ea6b8df4eefc033a9d" }, // 9
    { "iwlwifi-Qu-b0-jf-b0-77.ucode", "intel/iwlwifi/iwlwifi-Qu-b0-jf-b0-77.ucode", 1323296, "b66c0551a5c6c3db23d32d05914ee5450ed1af98e4c4723d04906db443cc9c5e" }, // 10
    { "iwlwifi-Qu-c0-hr-b0-77.ucode", "intel/iwlwifi/iwlwifi-Qu-c0-hr-b0-77.ucode", 1406592, "a250e179666288396e19ff15c307edfe8f089341c8713a22b457b7304fc1a6fe" }, // 11
    { "iwlwifi-Qu-c0-jf-b0-77.ucode", "intel/iwlwifi/iwlwifi-Qu-c0-jf-b0-77.ucode", 1323312, "d54ea577cc799b2e53b55fc320f6d9b6742d6582af7359fed21c89495d315077" }, // 12
    { "iwlwifi-QuZ-a0-hr-b0-77.ucode", "intel/iwlwifi/iwlwifi-QuZ-a0-hr-b0-77.ucode", 1406720, "39d79587dd035bc84172b6bcf6de81217560088b0ceb06304d5121ba56db8d83" }, // 13
    { "iwlwifi-QuZ-a0-jf-b0-77.ucode", "intel/iwlwifi/iwlwifi-QuZ-a0-jf-b0-77.ucode", 1323320, "5a9aef304c60d92b26878bf0c7e0c138776b71e5ce772de2f0fb7455d5340478" }, // 14
    { "iwlwifi-cc-a0-77.ucode", "intel/iwlwifi/iwlwifi-cc-a0-77.ucode", 1368100, "1866a58a1daee56b120362122d5f7548b443b53d33f2558a7e4407d58fd27dab" }, // 15
    { "iwlwifi-so-a0-gf-a0-89.ucode", "intel/iwlwifi/iwlwifi-so-a0-gf-a0-89.ucode", 1737012, "fae8230ebd1426dfb7d5b5594fdd89e346af5144080659d010b8d2a2fd2f7d4a" }, // 16
    { "iwlwifi-so-a0-gf-a0.pnvm", "intel/iwlwifi/iwlwifi-so-a0-gf-a0.pnvm", 55152, "78abe08cf33bc209b96a887c7e3db8855a1d9650edacf849c4fa0d4596bcfac5" }, // 17
    { "iwlwifi-so-a0-gf4-a0-89.ucode", "intel/iwlwifi/iwlwifi-so-a0-gf4-a0-89.ucode", 1591984, "3c5cff92f786a238fc07d3c291ca1fd603bc9ad2fbbe4a024ef7d8b1420558a4" }, // 18
    { "iwlwifi-so-a0-gf4-a0.pnvm", "intel/iwlwifi/iwlwifi-so-a0-gf4-a0.pnvm", 27860, "e646e72fb06ad9b63abe4c73a3e8aa9ccbd73ba8b7414f3fcd899fab22523fea" }, // 19
    { "iwlwifi-so-a0-hr-b0-89.ucode", "intel/iwlwifi/iwlwifi-so-a0-hr-b0-89.ucode", 1527004, "6c4a1b2b4720865ee954a055b5aac19377187b142e1b7c5567524c61445bde20" }, // 20
    { "iwlwifi-so-a0-jf-b0-77.ucode", "intel/iwlwifi/iwlwifi-so-a0-jf-b0-77.ucode", 1446036, "9dccba0a8ba98483cb8385398d013b693b5b37cbff9402763ba215cc4921386c" }, // 21
    { "iwlwifi-ty-a0-gf-a0-89.ucode", "intel/iwlwifi/iwlwifi-ty-a0-gf-a0-89.ucode", 1679080, "792478ef7752595525379a5068e2d47e310a2c344636b7df866c54746ced1dc0" }, // 22
    { "iwlwifi-ty-a0-gf-a0.pnvm", "intel/iwlwifi/iwlwifi-ty-a0-gf-a0.pnvm", 55020, "9697e327f8171454b3c19b1ec9449753d5b934d4e91722f469616818a6d477b0" }, // 23
    { "iwlwifi-ma-b0-gf-a0-89.ucode", "intel/iwlwifi/iwlwifi-ma-b0-gf-a0-89.ucode", 1752976, "83c358a33c66bd41f753ee8e0e4fff5c9741694a397ac13a61e851e6bcf5dd6b" }, // 24
    { "iwlwifi-ma-b0-gf-a0.pnvm", "intel/iwlwifi/iwlwifi-ma-b0-gf-a0.pnvm", 55072, "65ccc7ed05c0ecb3ea0374b607ecacfdc693df4e5cbf825a4c91f71ce8fa9b7b" }, // 25
    { "iwlwifi-ma-b0-gf4-a0-89.ucode", "intel/iwlwifi/iwlwifi-ma-b0-gf4-a0-89.ucode", 1605016, "2469b6bdd91a42fe9a57f5004a3e63838718147b5f604652a505d2db0cb28d48" }, // 26
    { "iwlwifi-ma-b0-gf4-a0.pnvm", "intel/iwlwifi/iwlwifi-ma-b0-gf4-a0.pnvm", 27820, "ed9f78deb780a6c50aa0ac594558f3d3324cc57f38a31302c9d71ea853719fda" }, // 27
    { "iwlwifi-ma-b0-hr-b0-89.ucode", "intel/iwlwifi/iwlwifi-ma-b0-hr-b0-89.ucode", 1539836, "3cdc5ae5fcbf3c4638758bef28b7695c010bd14d57d46357235923f2569b0ad7" }, // 28
    { "iwlwifi-bz-b0-fm-c0-93.ucode", "intel/iwlwifi/iwlwifi-bz-b0-fm-c0-93.ucode", 1931432, "5f817e8b9c2b0f3e79b15a171edaec8531707e454bf935c6bce29cc890de9b30" }, // 29
    { "iwlwifi-bz-b0-fm-c0.pnvm", "intel/iwlwifi/iwlwifi-bz-b0-fm-c0.pnvm", 295356, "2da92f02418fbde8d8210eb582d9697faa222f8ee2da229e29b8a108ea5c4c5c" }, // 30
    { "iwlwifi-bz-b0-gf-a0-92.ucode", "intel/iwlwifi/iwlwifi-bz-b0-gf-a0-92.ucode", 1757392, "d7f6592b0c0e425fe6eec9658e4d79fd77b9199b3b0456a4ec8f81c8ad68457b" }, // 31
    { "iwlwifi-bz-b0-gf-a0.pnvm", "intel/iwlwifi/iwlwifi-bz-b0-gf-a0.pnvm", 55208, "f9d1db89359af5426d4b912eddbccc29260c98991ea2b5be07154519198f3572" }, // 32
    { "iwlwifi-bz-b0-hr-b0-93.ucode", "intel/iwlwifi/iwlwifi-bz-b0-hr-b0-93.ucode", 1563992, "e221347246db6e0d68e46fe0b4bfd4e088766c5ced39a6b4105624f3a10af8bc" }, // 33
    { "iwlwifi-bz-b0-hr-b0.pnvm", "intel/iwlwifi/iwlwifi-bz-b0-hr-b0.pnvm", 1788, "9c6bfcd07d6e15711eb8e5e7aba83018999c2d65079fe38997641001c0a46eeb" }, // 34
    { "iwlwifi-gl-c0-fm-c0-92.ucode", "intel/iwlwifi/iwlwifi-gl-c0-fm-c0-92.ucode", 1913128, "c7092f1f78676f9e9c2c4d12716401db2116b009c5d7c464e8387c5b1c645d6f" }, // 35
    { "iwlwifi-gl-c0-fm-c0.pnvm", "intel/iwlwifi/iwlwifi-gl-c0-fm-c0.pnvm", 295036, "f481e3b0403ca43a0a444b01c04fa4d1582868afcb026b1e697905f0039ccfa3" }, // 36
    { "mediatek/WIFI_RAM_CODE_MT7961_1.bin", "mediatek/WIFI_RAM_CODE_MT7961_1.bin", 792036, "b94217a951518a9c14095765f367bc5dd7698f2dc033941d6f18fc2ebd6a2ab9" }, // 37
    { "mediatek/WIFI_MT7961_patch_mcu_1_2_hdr.bin", "mediatek/WIFI_MT7961_patch_mcu_1_2_hdr.bin", 92192, "a276c06c2b772adb50b86639d33c82824ff4c21d617feb78caea74c040b873f6" }, // 38
    { "mediatek/WIFI_RAM_CODE_MT7922_1.bin", "mediatek/WIFI_RAM_CODE_MT7922_1.bin", 1231252, "d100e5e04c324fc8da6302112d1e0b4fac952286447d2419eabcd8fb0a1f5b93" }, // 39
    { "mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin", "mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin", 137632, "7fc9075d6d54b31e0539734614ca971fa52caf41b642a3000c8a4501591a4d98" }, // 40
    { "mediatek/WIFI_RAM_CODE_MT7961_1a.bin", "mediatek/WIFI_RAM_CODE_MT7961_1a.bin", 802808, "3edec74ffe341b917e7fa4ddb2b68851411f2416555f10619a5900fa4b141e6c" }, // 41
    { "mediatek/WIFI_MT7961_patch_mcu_1a_2_hdr.bin", "mediatek/WIFI_MT7961_patch_mcu_1a_2_hdr.bin", 100384, "a766c4e39815e554c80ce5b1596095ff283a60db93356679fecd6494f71cee23" }, // 42
    { "mediatek/mt7925/WIFI_RAM_CODE_MT7925_1_1.bin", "mediatek/mt7925/WIFI_RAM_CODE_MT7925_1_1.bin", 1392088, "23ff53b4bb639b30481e2e06bb1688569ad1ba971b897936db539882abfbd120" }, // 43
    { "mediatek/mt7925/WIFI_MT7925_PATCH_MCU_1_1_hdr.bin", "mediatek/mt7925/WIFI_MT7925_PATCH_MCU_1_1_hdr.bin", 188192, "8eb46014d2a6b4124472eee7476d995008a6f40b1daffef87eb42f30d98699e1" }, // 44
    { "rtw89/rtw8852b_fw-1.bin", "rtw89/rtw8852b_fw-1.bin", 1245944, "5b68415e3bfe72715d63a70703d4471b04b5475b8ff69cfdc8cdf48233cd5d3a" }, // 45
    { "rtw89/rtw8852c_fw-1.bin", "rtw89/rtw8852c_fw-1.bin", 2375560, "95e4226f7a4c2a506a5ea2bb8b6247842dd12fc312639750881c5bfdec7bbec5" }, // 46
    { "ath11k/QCA6390/hw2.0/board-2.bin", "ath11k/QCA6390/hw2.0/board-2.bin", 231980, "4aa9f0fe15e9e2b6f9bb13b7187ed8ce035d9d46fb65fac5d5eba2c4e7edc091" }, // 47
    { "ath11k/QCA6390/hw2.0/amss.bin", "ath11k/QCA6390/hw2.0/amss.bin", 3628672, "8ab2a06422e3989012df423bb6a156fde2c3feb4cd5db4c5d3588f674dc872ff" }, // 48
    { "ath11k/QCA6390/hw2.0/m3.bin", "ath11k/QCA6390/hw2.0/m3.bin", 266684, "1921d25edb52f90a7a0acc7275861e14399f904d579aae9f7ab1c4d28533fad6" }, // 49
    { "ath11k/QCN9074/hw1.0/board-2.bin", "ath11k/QCN9074/hw1.0/board-2.bin", 786836, "dbf0ca14aa1229eccd48f26f1026901b9718b143bd30b51b8ea67c84ba6207f1" }, // 50
    { "ath11k/QCN9074/hw1.0/amss.bin", "ath11k/QCN9074/hw1.0/amss.bin", 4227408, "063b6adbc9fc66143a828d03b92ac16c2619d02507a945e663ce331cc1128608" }, // 51
    { "ath11k/QCN9074/hw1.0/m3.bin", "ath11k/QCN9074/hw1.0/m3.bin", 340108, "3cf2cff8b014986edfd45c595f9702096157e8148d36b51f9a8f71e6c5fb37ba" }, // 52
    { "ath11k/QCA2066/hw2.1/board-2.bin", "ath11k/QCA2066/hw2.1/board-2.bin", 745440, "60ee3a07848d9801737b93412f361cbdcb45a05b54990bc0a66f5ca4f3d7c47b" }, // 53
    { "ath11k/QCA2066/hw2.1/amss.bin", "ath11k/QCA2066/hw2.1/amss.bin", 5349376, "6be9c2264898c0190fb39befa5f42d07413014db772daaedd56031415d9880ae" }, // 54
    { "ath11k/QCA2066/hw2.1/m3.bin", "ath11k/QCA2066/hw2.1/m3.bin", 266684, "ad0695237371978d20712e1e1e80d439fb47d4ffc4191233018496eed7944761" }, // 55
    { "ath11k/WCN6855/hw2.0/board-2.bin", "ath11k/WCN6855/hw2.0/board-2.bin", 7479440, "3a92de58509ee13d417241a6b17be446fa3b0fa938c4cbd8492b1be25ae0f4a7" }, // 56
    { "ath11k/WCN6855/hw2.0/amss.bin", "ath11k/WCN6855/hw2.0/amss.bin", 4988928, "e12b23ddc4b8d2d2a10a651a5d6fdcd00f60fcae884d2cf5dad17627211fcdfd" }, // 57
    { "ath11k/WCN6855/hw2.0/m3.bin", "ath11k/WCN6855/hw2.0/m3.bin", 266684, "0c590881870d0e6e98fc7d393ce05690e09287933b1b535e935bf5d98b77713f" }, // 58
    { "ath11k/WCN6855/hw2.0/regdb.bin", "ath11k/WCN6855/hw2.0/regdb.bin", 24310, "e1b774b1feda4cab01f5a26089124059539fc31544ac34129dce45c8ff26d645" }, // 59
    { "ath11k/WCN6855/hw2.1/board-2.bin", "ath11k/WCN6855/hw2.0/board-2.bin", 7479440, "3a92de58509ee13d417241a6b17be446fa3b0fa938c4cbd8492b1be25ae0f4a7" }, // 60
    { "ath11k/WCN6855/hw2.1/amss.bin", "ath11k/WCN6855/hw2.0/amss.bin", 4988928, "e12b23ddc4b8d2d2a10a651a5d6fdcd00f60fcae884d2cf5dad17627211fcdfd" }, // 61
    { "ath11k/WCN6855/hw2.1/m3.bin", "ath11k/WCN6855/hw2.0/m3.bin", 266684, "0c590881870d0e6e98fc7d393ce05690e09287933b1b535e935bf5d98b77713f" }, // 62
    { "ath11k/WCN6855/hw2.1/regdb.bin", "ath11k/WCN6855/hw2.0/regdb.bin", 24310, "e1b774b1feda4cab01f5a26089124059539fc31544ac34129dce45c8ff26d645" }, // 63
    { "ath12k/QCN9274/hw2.0/firmware-2.bin", "ath12k/QCN9274/hw2.0/firmware-2.bin", 16035896, "5115c1c1e91278f0c50dcf2bbdacf9ba666cd5e99d225005c4d462d234deebfc" }, // 64
    { "ath12k/QCN9274/hw2.0/board-2.bin", "ath12k/QCN9274/hw2.0/board-2.bin", 2626240, "dd555916722b633c22b1a458e8f2ba3010c5db658f7be55551a2df2206a4ff18" }, // 65
    { "ath12k/WCN7850/hw2.0/board-2.bin", "ath12k/WCN7850/hw2.0/board-2.bin", 2431968, "6a98237c743d864773a547e81e23f0c6dc721dcd7331926bee7381e2152e00fd" }, // 66
    { "ath12k/WCN7850/hw2.0/amss.bin", "ath12k/WCN7850/hw2.0/amss.bin", 6090816, "43aadfd3df887f27de74020273aee484bac6a31dd53068f91baf2a9b094d6a68" }, // 67
    { "ath12k/WCN7850/hw2.0/m3.bin", "ath12k/WCN7850/hw2.0/m3.bin", 299660, "0e72f44df7defc269fe92dcea25d4d409046c04b77d41c510c52879b3dfc1055" }, // 68
    { "i915/bxt_dmc_ver1_07.bin", "i915/bxt_dmc_ver1_07.bin", 8380, "b4036e7698130c7a59637e543f6c614495c7076666104a2079d011f0923455f5" }, // 69
    { "i915/skl_dmc_ver1_27.bin", "i915/skl_dmc_ver1_27.bin", 8928, "d3b6dc1a39bb2aeb37a1179f2b4e8145c24986da78c533571a5712dc91ec3f61" }, // 70
    { "i915/glk_dmc_ver1_04.bin", "i915/glk_dmc_ver1_04.bin", 8800, "412d3a3ed68908b983ff16cfe496e969c9fd31f94283e0872d7e5413c7bee504" }, // 71
    { "i915/kbl_dmc_ver1_04.bin", "i915/kbl_dmc_ver1_04.bin", 8840, "2cde41c3e5ad181423bcc3e98ff9c49f743c88f18646af4d0b3c3a9664b831a1" }, // 72
    { "i915/icl_dmc_ver1_09.bin", "i915/icl_dmc_ver1_09.bin", 25952, "aafad1967679baa36e971e5331da73eea31c68239416432df83e71332755dc01" }, // 73
    { "i915/adlp_dmc.bin", "i915/adlp_dmc.bin", 79088, "3516de2e134ddcf3b319c75d2e437779fecbd58cbb77234bd6f297c544e92ccb" }, // 74
    { "i915/adlp_guc_70.bin", "i915/adlp_guc_70.bin", 347904, "b7a800cbdcdf687e7b1c81f3316d040ab75fa3e5c698ebc356f077af17462ef8" }, // 75
    { "i915/tgl_huc.bin", "i915/tgl_huc.bin", 589888, "dbb1316bac13a76427ffa7827e52b5b9affe8a4cadd23dc22e2a54e35c53bdad" }, // 76
    { "i915/adls_dmc_ver2_01.bin", "i915/adls_dmc_ver2_01.bin", 18704, "96e426ed7e80f0cc6644ada1928f4d02b163ff59b14b2339aa28a374d65a5b19" }, // 77
    { "i915/tgl_guc_70.bin", "i915/tgl_guc_70.bin", 335360, "2f1f57a1b23d186f2592318d1e07a1365968932841ccb3e7177c516ba006e2f6" }, // 78
    { "i915/dg1_dmc_ver2_02.bin", "i915/dg1_dmc_ver2_02.bin", 16624, "89576b82489737ae1b4cd057f471363a75baeb7590d76a15e17895ad38e6c09d" }, // 79
    { "i915/dg1_guc_70.bin", "i915/dg1_guc_70.bin", 321472, "967e94b887024351aa363f882d3cbd0bf5fc4f5f47fd113faf8c19fb565c21a9" }, // 80
    { "i915/dg1_huc.bin", "i915/dg1_huc.bin", 589888, "ee9a00ca754931ab045e2e3e862e7b33c9ba87f6ae90aa18335b7a7a7ee87d16" }, // 81
    { "i915/rkl_dmc_ver2_03.bin", "i915/rkl_dmc_ver2_03.bin", 18476, "139ce0eb873a13679a4685463cdacf6d247073ce286c8a5bca443ef1d17ee2ac" }, // 82
    { "i915/dg2_dmc_ver2_08.bin", "i915/dg2_dmc_ver2_08.bin", 22540, "cac5204087bba70a81c53778846340e57a4e35e5959b7b42006969f6e5f45466" }, // 83
    { "i915/dg2_guc_70.bin", "i915/dg2_guc_70.bin", 381760, "e6e3f8b4480ba976c89c491ac736d6ce41fa82e0cf5726d0763142da3fe8a63b" }, // 84
    { "i915/dg2_huc_gsc.bin", "i915/dg2_huc_gsc.bin", 630784, "045db8407373e0d688f17fc5e75621d7d0b7bdeb6eb67ba36c656aec145fe8fb" }, // 85
    { "i915/mtl_dmc.bin", "i915/mtl_dmc.bin", 52712, "1b3b826195d50fae6611d29e0eb348e641a3ada3e0436ee0b987124f47a0e0db" }, // 86
    { "i915/mtl_guc_70.bin", "i915/mtl_guc_70.bin", 320320, "7794f0b6abe5fcd9c6f47035dafe2199f30a6e7d230bd5a53fbf8005a60e5911" }, // 87
    { "i915/mtl_huc_gsc.bin", "i915/mtl_huc_gsc.bin", 561152, "3ea23f39e946122d1446565d1a07c0866bf3e3c8819b43134925371d877ca4cd" }, // 88
    { "i915/mtl_gsc_1.bin", "i915/mtl_gsc_1.bin", 1142784, "01e8e2bb0eae90e3b4471703bb04d1bd13adb43373480fb10be6f101b877e0f3" }, // 89
    { "i915/tgl_dmc_ver2_12.bin", "i915/tgl_dmc_ver2_12.bin", 19760, "3c013ef0ad96ba73aee8e5bd04a8e27cc9b1c6e9183b1a83ce124485f325afca" }, // 90
    { "rtl_nic/rtl8168d-1.fw", "rtl_nic/rtl8168d-1.fw", 1492, "ded779f55b3fc5bb8576b2d2b6c724581c72160b3c2f88e33b42dc6c2c4e70b0" }, // 91
    { "rtl_nic/rtl8168d-2.fw", "rtl_nic/rtl8168d-2.fw", 1324, "35dd68c01a7b24f6e554bd2c0b9cf57cf962a826651f66e75ffcea37cf2c3bb9" }, // 92
    { "rtl_nic/rtl8105e-1.fw", "rtl_nic/rtl8105e-1.fw", 2076, "03f7ee92f1a7c1723ac7a7447ae006930c9bb07e1d77c3d12bc70cc0d855bb00" }, // 93
    { "rtl_nic/rtl8168e-1.fw", "rtl_nic/rtl8168e-1.fw", 5500, "c38d6818a99336c8e43883bbc136f9fab3b1b470ec0e86c61bf5dac617fe94bd" }, // 94
    { "rtl_nic/rtl8168e-2.fw", "rtl_nic/rtl8168e-2.fw", 3920, "0a489929b270df1533645a75d55ff357fd66e42057aa4e198ab738930de39386" }, // 95
    { "rtl_nic/rtl8168e-3.fw", "rtl_nic/rtl8168e-3.fw", 3872, "1287fdd82ff2f60d75c9970c108b49cfd11456ad3fe29c9666b8539a35777dbf" }, // 96
    { "rtl_nic/rtl8168f-1.fw", "rtl_nic/rtl8168f-1.fw", 3424, "ed3794c651d38b807168c7c49431bb8036922b16766588c520a20287f277615d" }, // 97
    { "rtl_nic/rtl8168f-2.fw", "rtl_nic/rtl8168f-2.fw", 1232, "5586b2093502f7dec762f23091fa90d6d8731e7d873509072ce2eae23ab8ee99" }, // 98
    { "rtl_nic/rtl8402-1.fw", "rtl_nic/rtl8402-1.fw", 1824, "a14adee93b7c7ecc738137d910334761ecf9c64d3addeccbd024a2f902f7f808" }, // 99
    { "rtl_nic/rtl8411-1.fw", "rtl_nic/rtl8411-1.fw", 2112, "e66a3183787c80987e1e36c9f7d4b2c3cd5d976640b83f462702f914febc4b38" }, // 100
    { "rtl_nic/rtl8106e-1.fw", "rtl_nic/rtl8106e-1.fw", 1856, "b249074519d87ff8bde17185894333c993f25f747f221305cf69a5d7b4519674" }, // 101
    { "rtl_nic/rtl8168g-2.fw", "rtl_nic/rtl8168g-2.fw", 4896, "f878ec719f78e0b104bc73362a9862611858bec893f58a1b3b289a0a57d71d25" }, // 102
    { "rtl_nic/rtl8168g-3.fw", "rtl_nic/rtl8168g-3.fw", 832, "e4d5e62b0a5a097af34c7aa3c55f634fd5be2c232e02c6b983ebd7e699cb27e9" }, // 103
    { "rtl_nic/rtl8106e-2.fw", "rtl_nic/rtl8106e-2.fw", 832, "ba4f7ed4bac4768810ba8a6c118457f5912f61a0380aa4fb322093caf52de0ef" }, // 104
    { "rtl_nic/rtl8411-2.fw", "rtl_nic/rtl8411-2.fw", 1040, "80dbdacba4d5dfee46b6c2b4e433f6f2eeb756d29ad46bf2362ba20c8ec594b1" }, // 105
    { "rtl_nic/rtl8168h-2.fw", "rtl_nic/rtl8168h-2.fw", 976, "0b4beab008e308f28296c13188ee23edfeff7d865e398a7ade170495c8cec7e6" }, // 106
    { "rtl_nic/rtl8107e-2.fw", "rtl_nic/rtl8107e-2.fw", 976, "edc3a14a76852c411c4af5514dae5d55be37873f56a7563f80db7a76f2dc1ba7" }, // 107
    { "rtl_nic/rtl8168fp-3.fw", "rtl_nic/rtl8168fp-3.fw", 336, "c526c06aa0ab8d9b57ba2b730bb1e40a1c3513f8591e238dceb2e0f45210ed27" }, // 108
    { "rtl_nic/rtl8125a-3.fw", "rtl_nic/rtl8125a-3.fw", 3456, "3f6c328af0ceff5969c729edf0f535e8bb2a9b9e05d15b6be3199a3e6d421b99" }, // 109
    { "rtl_nic/rtl8125b-2.fw", "rtl_nic/rtl8125b-2.fw", 3328, "529bf1c25c97ff52b401090d00ff89cc22351012336e5a0c9662728a3ee909ef" }, // 110
    { "rtl_nic/rtl8125d-1.fw", "rtl_nic/rtl8125d-1.fw", 17168, "bc3c82939f02df2f58a17e7354096375001a80a5c1ca3f459c555d5a7d42bf1b" }, // 111
    { "rtl_nic/rtl8126a-2.fw", "rtl_nic/rtl8126a-2.fw", 29248, "2ffa201aa7dec5e3726e268a10342b175ae8de4fa9f39f535bbbbf5cb8245879" }, // 112
    { "rtl_nic/rtl8126a-3.fw", "rtl_nic/rtl8126a-3.fw", 13232, "18ffaf3b873d217bf780503a80f04fe2b03c088ba2d0c2a3d626145cb8e53b26" }, // 113
    { "tigon/tg3.bin", "tigon/tg3.bin", 2668, "8c2d7ba213e319b88d047fbaa218c9e5d974c8ec1931865580aa120aa59541fa" }, // 114
    { "tigon/tg357766.bin", "tigon/tg357766.bin", 144, "7b99e2110443767f0dd7d18b7db28370f7b3c46ed0701eeceec70a9e72db117b" }, // 115
    { "tigon/tg3_tso.bin", "tigon/tg3_tso.bin", 7004, "519197f0b5431733845b9542c5d94972639c6b9475a3091e06aabb0491c8a8ea" }, // 116
    { "tigon/tg3_tso5.bin", "tigon/tg3_tso5.bin", 3884, "bbe0b8b8e5d53dae4f56675aacbb88f01b473ed7978bcc8b192ecdf39b60ba03" }, // 117
    { "rtl_nic/rtl8153a-2.fw", "rtl_nic/rtl8153a-2.fw", 1768, "7d4f422ec0e8141576c1b486fe6b7c6ce8ec9ea1f650815fd4058878c038366d" }, // 118
    { "rtl_nic/rtl8153a-3.fw", "rtl_nic/rtl8153a-3.fw", 1440, "c7099a1b0fc80e02ff7276aacbb08b5771e2f5c763fb76a7a8df3a89d58d8208" }, // 119
    { "rtl_nic/rtl8153a-4.fw", "rtl_nic/rtl8153a-4.fw", 1184, "99a05414fc0ae3b99a453d73b5cae90bfa6d371320f78011fc58cb03a33e2a09" }, // 120
    { "rtl_nic/rtl8153b-2.fw", "rtl_nic/rtl8153b-2.fw", 1880, "137c9c752e8648ecfcf3b74ffc7d675c098145c222e2969721e6257af31716bc" }, // 121
    { "rtl_nic/rtl8153c-1.fw", "rtl_nic/rtl8153c-1.fw", 832, "bbe5f74bd2625b71c9a70e0588472ef670b5eeb65f83b1202cd25b3381720a3f" }, // 122
    { "rtl_nic/rtl8156a-2.fw", "rtl_nic/rtl8156a-2.fw", 4024, "7b50f4a307bde7b3f384935537c4d9705457fa42613eb0003ffbc4e19461a1e0" }, // 123
    { "rtl_nic/rtl8156b-2.fw", "rtl_nic/rtl8156b-2.fw", 5776, "5a3b21e27305876af8eac4b9bd11a821487b338e4ac1b58b8be8d23467d3f91f" }, // 124
    { "regulatory.db", "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain/regulatory.db?h=master-2026-09-03", 6348, "7e236caecd939c8ec98be4870bf30422f28ffef2565a38aaaa2d9ddabd0c2641" }, // 125
    { "regulatory.db.p7s", "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain/regulatory.db.p7s?h=master-2026-09-03", 1085, "50332f0db09b8bcc719235ec4985c27377f2cc2f42abb7b5dcf951866c5a888a" }, // 126
    { "nvidia/gb205/gsp/gsp-570.144.bin", "nvidia/ga102/gsp/gsp-570.144.bin", 63571696, "a8c3ebeed280323aedb51c061f321e73379cce7a9ae643a33dd03915df027f7f" }, // 127
    { "nvidia/gb205/gsp/bootloader-570.144.bin", "nvidia/gb202/gsp/bootloader-570.144.bin", 200812, "d40b48e431d1707dc77af3605db358ed7a32ebfc2830eb74de2eddb4d3025071" }, // 128
    { "nvidia/gb205/gsp/fmc-570.144.bin", "nvidia/gb202/gsp/fmc-570.144.bin", 199820, "cb59a35c1d4bd1274d7267fd10243c29f843ff41c851b9cbd59f5af2ddd7fece" }, // 129
    { "intel/ibt-0291-0291.ddc", "intel/ibt-0291-0291.ddc", 4, "e0fb10fe29f60607d6507ced3f697492d9611f62c4765feaee59c4bd4101d3e7" }, // 130
    { "intel/ibt-0291-0291.sfi", "intel/ibt-0291-0291.sfi", 978976, "ab04144f4b05dbd7baa2e3b0def81b87e27652accc35193582468f570f606018" }, // 131
};

static const uint16_t lg_fw_dev_blob[] = {
    0, 1, 4, 6, 5, 3, 2, 29, 30, 31, 32, 33, 34, 35, 36, 47, 48, 49, 53, 54, 55, 56, 57, 58,
    59, 60, 61, 62, 63, 50, 51, 52, 66, 67, 68, 64, 65, 69, 70, 71, 72, 73, 74, 75, 76, 76, 77, 74,
    76, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 76, 77, 78, 9, 10, 11, 12, 13, 14, 7,
    8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 16, 17, 18,
    19, 20, 21, 24, 25, 26, 27, 28, 7, 39, 40, 37, 38, 41, 42, 43, 44, 127, 128, 129, 91, 92, 93, 94,
    95, 96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 45, 46, 114, 115, 116,
    117, 130, 131
};

// most specific entries (a subvendor or subdevice) first.
static const LgFwDev lg_fw_devs[] = {
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4020, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x402A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4060, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4062, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x406A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4070, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4072, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4160, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4162, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4170, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4420, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4460, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4462, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x446A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4470, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4472, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4560, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4570, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x486E, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4870, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4A6C, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4A6E, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4A70, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4C60, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x4C70, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x5070, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x5072, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x5170, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0x5770, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC020, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC02A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC060, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC062, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC06A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC070, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC072, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC160, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC162, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC170, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC360, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC420, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC460, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC462, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC470, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC472, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC560, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC570, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC760, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xC770, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xCC60, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B1, 0xFFFF, 0xCC70, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4220, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4260, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4262, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x426A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4270, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4272, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4360, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0x4370, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC220, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC260, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC262, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC26A, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC270, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC272, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B2, 0xFFFF, 0xC370, 0, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0060, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0062, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0070, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0072, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0170, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0172, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0470, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x0472, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x1070, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x1170, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8060, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8062, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8070, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8072, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8170, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8172, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8470, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B3, 0xFFFF, 0x8570, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B4, 0xFFFF, 0x0270, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B4, 0xFFFF, 0x0272, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B4, 0xFFFF, 0x0370, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B4, 0xFFFF, 0x8270, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B4, 0xFFFF, 0x8272, 1, 1 },
    { "iwlwifi", 0x8086, 0x08B4, 0xFFFF, 0x8370, 1, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x1010, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5000, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5002, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x500A, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5010, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5012, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5020, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x502A, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5090, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5100, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5102, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5110, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5190, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5400, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5410, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5412, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5420, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5490, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5510, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5590, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5C10, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x5F10, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9000, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x900A, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9010, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9012, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9110, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9112, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9400, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9410, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9510, 2, 1 },
    { "iwlwifi", 0x8086, 0x095A, 0xFFFF, 0x9E10, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5200, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5202, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x520A, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5210, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5212, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5290, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5302, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x5310, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x9200, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x9210, 2, 1 },
    { "iwlwifi", 0x8086, 0x095B, 0xFFFF, 0x9310, 2, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0000, 3, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0004, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0012, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0044, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0050, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0110, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0130, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0132, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0150, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x01F0, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0250, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0810, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0850, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0910, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0930, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x0950, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1012, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1050, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x10B0, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1110, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1130, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1132, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x1150, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x4010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x8010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x8050, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x8110, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x8130, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x8132, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x8150, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x9010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x9050, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x9110, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x9130, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x9132, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0x9150, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xB0B0, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xC010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xC050, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xC110, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xD010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xD050, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F3, 0xFFFF, 0xD0B0, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F4, 0xFFFF, 0x0030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F4, 0xFFFF, 0x1030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F4, 0xFFFF, 0x8030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F4, 0xFFFF, 0x9030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F4, 0xFFFF, 0xC030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F4, 0xFFFF, 0xD030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F5, 0xFFFF, 0x0010, 4, 1 },
    { "iwlwifi", 0x8086, 0x24F6, 0xFFFF, 0x0030, 4, 1 },
    { "iwlwifi", 0x8086, 0x24FB, 0xFFFF, 0x0000, 5, 1 },
    { "iwlwifi", 0x8086, 0x24FB, 0xFFFF, 0x2010, 5, 1 },
    { "iwlwifi", 0x8086, 0x24FB, 0xFFFF, 0x2050, 5, 1 },
    { "iwlwifi", 0x8086, 0x24FB, 0xFFFF, 0x2110, 5, 1 },
    { "iwlwifi", 0x8086, 0x24FB, 0xFFFF, 0x2150, 5, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0010, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0012, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0014, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0050, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0110, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0130, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0150, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0810, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0850, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0910, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0930, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x0950, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x1010, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x1012, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x1014, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x10D0, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x1110, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x1130, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x3E01, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x3E02, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x8010, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x8050, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x8110, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x8130, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x9010, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x9074, 3, 1 },
    { "iwlwifi", 0x8086, 0x24FD, 0xFFFF, 0x9110, 3, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x4010, 6, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x4012, 6, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x4110, 6, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x4410, 6, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x4510, 6, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x8010, 6, 1 },
    { "iwlwifi", 0x8086, 0x3165, 0xFFFF, 0x8110, 6, 1 },
    { "iwlwifi", 0x8086, 0x3166, 0xFFFF, 0x4210, 6, 1 },
    { "iwlwifi", 0x8086, 0x3166, 0xFFFF, 0x4212, 6, 1 },
    { "iwlwifi", 0x8086, 0x3166, 0xFFFF, 0x4310, 6, 1 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0000, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0090, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0094, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0098, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x009C, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x00C0, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x00C4, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x00E0, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x00E4, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x00E8, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x00EC, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0100, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0110, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0114, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0118, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x011C, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0310, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0314, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0510, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x0A10, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x1671, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x1672, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x1771, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x1772, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x1791, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x1792, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x4090, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x40C4, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x40E0, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x4110, 7, 8 },
    { "iwlwifi", 0x8086, 0xA840, 0xFFFF, 0x4314, 7, 8 },
    { "ath11k", 0x17CB, 0x1101, 0xFFFF, 0xFFFF, 15, 3 },
    { "ath11k", 0x17CB, 0x1103, 0xFFFF, 0xFFFF, 18, 11 },
    { "ath11k", 0x17CB, 0x1104, 0xFFFF, 0xFFFF, 29, 3 },
    { "ath12k", 0x17CB, 0x1107, 0xFFFF, 0xFFFF, 32, 3 },
    { "ath12k", 0x17CB, 0x1109, 0xFFFF, 0xFFFF, 35, 2 },
    { "i915", 0x8086, 0x0A84, 0xFFFF, 0xFFFF, 37, 1 },
    { "i915", 0x8086, 0x1902, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1906, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x190A, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x190B, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x190E, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1912, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1913, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1915, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1916, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1917, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x191A, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x191B, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x191D, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x191E, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1921, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1923, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1926, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1927, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x192A, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x192B, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x192D, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1932, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x193A, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x193B, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x193D, 0xFFFF, 0xFFFF, 38, 1 },
    { "i915", 0x8086, 0x1A84, 0xFFFF, 0xFFFF, 37, 1 },
    { "i915", 0x8086, 0x1A85, 0xFFFF, 0xFFFF, 37, 1 },
    { "i915", 0x8086, 0x3184, 0xFFFF, 0xFFFF, 39, 1 },
    { "i915", 0x8086, 0x3185, 0xFFFF, 0xFFFF, 39, 1 },
    { "i915", 0x8086, 0x3E90, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E91, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E92, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E93, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E94, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E96, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E98, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E99, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E9A, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E9B, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3E9C, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA0, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA1, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA2, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA3, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA4, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA5, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA6, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA7, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA8, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x3EA9, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x4541, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4551, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4555, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4557, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4570, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4571, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4626, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x4628, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x462A, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x4680, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x4682, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x4688, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x468A, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x468B, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x4690, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x4692, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x4693, 0xFFFF, 0xFFFF, 45, 2 },
    { "i915", 0x8086, 0x46A0, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46A1, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46A2, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46A3, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46A6, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46A8, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46AA, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46B0, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46B1, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46B2, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46B3, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46C0, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46C1, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46C2, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46C3, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0x46D0, 0xFFFF, 0xFFFF, 47, 3 },
    { "i915", 0x8086, 0x46D1, 0xFFFF, 0xFFFF, 47, 3 },
    { "i915", 0x8086, 0x46D2, 0xFFFF, 0xFFFF, 47, 3 },
    { "i915", 0x8086, 0x46D3, 0xFFFF, 0xFFFF, 47, 3 },
    { "i915", 0x8086, 0x46D4, 0xFFFF, 0xFFFF, 47, 3 },
    { "i915", 0x8086, 0x4905, 0xFFFF, 0xFFFF, 50, 3 },
    { "i915", 0x8086, 0x4906, 0xFFFF, 0xFFFF, 50, 3 },
    { "i915", 0x8086, 0x4907, 0xFFFF, 0xFFFF, 50, 3 },
    { "i915", 0x8086, 0x4908, 0xFFFF, 0xFFFF, 50, 3 },
    { "i915", 0x8086, 0x4909, 0xFFFF, 0xFFFF, 50, 3 },
    { "i915", 0x8086, 0x4C80, 0xFFFF, 0xFFFF, 53, 1 },
    { "i915", 0x8086, 0x4C8A, 0xFFFF, 0xFFFF, 53, 1 },
    { "i915", 0x8086, 0x4C8B, 0xFFFF, 0xFFFF, 53, 1 },
    { "i915", 0x8086, 0x4C8C, 0xFFFF, 0xFFFF, 53, 1 },
    { "i915", 0x8086, 0x4C90, 0xFFFF, 0xFFFF, 53, 1 },
    { "i915", 0x8086, 0x4C9A, 0xFFFF, 0xFFFF, 53, 1 },
    { "i915", 0x8086, 0x4E51, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4E55, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4E57, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4E61, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x4E71, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x5690, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5691, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5692, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5693, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5694, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5695, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5696, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5697, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A0, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A1, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A2, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A3, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A4, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A5, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56A6, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56B0, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56B1, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56B2, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56B3, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56BA, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56BB, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56BC, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56BD, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56BE, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56BF, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56C0, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56C1, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x56C2, 0xFFFF, 0xFFFF, 54, 3 },
    { "i915", 0x8086, 0x5902, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5906, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5908, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x590A, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x590B, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x590E, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5912, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5913, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5915, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5916, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5917, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x591A, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x591B, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x591C, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x591D, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x591E, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5921, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5923, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5926, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5927, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x593B, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x5A84, 0xFFFF, 0xFFFF, 37, 1 },
    { "i915", 0x8086, 0x5A85, 0xFFFF, 0xFFFF, 37, 1 },
    { "i915", 0x8086, 0x7D40, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7D41, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7D45, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7D51, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7D55, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7D60, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7D67, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7DD1, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x7DD5, 0xFFFF, 0xFFFF, 57, 4 },
    { "i915", 0x8086, 0x87C0, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x87CA, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x8A50, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A51, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A52, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A53, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A54, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A56, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A57, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A58, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A59, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A5A, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A5B, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A5C, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A5D, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A70, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x8A71, 0xFFFF, 0xFFFF, 41, 1 },
    { "i915", 0x8086, 0x9A40, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9A49, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9A59, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9A60, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9A68, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9A70, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9A78, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9AC0, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9AC9, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9AD9, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9AF8, 0xFFFF, 0xFFFF, 61, 1 },
    { "i915", 0x8086, 0x9B21, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9B41, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BA2, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BA4, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BA5, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BA8, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BAA, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BAC, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BC2, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BC4, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BC5, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BC6, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BC8, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BCA, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BCC, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BE6, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0x9BF6, 0xFFFF, 0xFFFF, 40, 1 },
    { "i915", 0x8086, 0xA720, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA721, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA780, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA781, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA782, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA783, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA788, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA789, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA78A, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA78B, 0xFFFF, 0xFFFF, 62, 3 },
    { "i915", 0x8086, 0xA7A0, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7A1, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7A8, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7A9, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7AA, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7AB, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7AC, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xA7AD, 0xFFFF, 0xFFFF, 42, 3 },
    { "i915", 0x8086, 0xB640, 0xFFFF, 0xFFFF, 57, 4 },
    { "iwlwifi", 0x8086, 0x02F0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0x06F0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0x2526, 0xFFFF, 0xFFFF, 71, 2 },
    { "iwlwifi", 0x8086, 0x271B, 0xFFFF, 0xFFFF, 71, 2 },
    { "iwlwifi", 0x8086, 0x271C, 0xFFFF, 0xFFFF, 71, 2 },
    { "iwlwifi", 0x8086, 0x2723, 0xFFFF, 0xFFFF, 73, 7 },
    { "iwlwifi", 0x8086, 0x2725, 0xFFFF, 0xFFFF, 80, 13 },
    { "iwlwifi", 0x8086, 0x2729, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x272B, 0xFFFF, 0xFFFF, 7, 8 },
    { "iwlwifi", 0x8086, 0x30DC, 0xFFFF, 0xFFFF, 104, 1 },
    { "iwlwifi", 0x8086, 0x31DC, 0xFFFF, 0xFFFF, 104, 1 },
    { "iwlwifi", 0x8086, 0x34F0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0x3DF0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0x43F0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0x4D40, 0xFFFF, 0xFFFF, 7, 8 },
    { "iwlwifi", 0x8086, 0x4DF0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0x51F0, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x51F1, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x54F0, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x7740, 0xFFFF, 0xFFFF, 7, 8 },
    { "iwlwifi", 0x8086, 0x7A70, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x7AF0, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x7E40, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x7F70, 0xFFFF, 0xFFFF, 93, 11 },
    { "iwlwifi", 0x8086, 0x9DF0, 0xFFFF, 0xFFFF, 104, 1 },
    { "iwlwifi", 0x8086, 0xA0F0, 0xFFFF, 0xFFFF, 65, 6 },
    { "iwlwifi", 0x8086, 0xA370, 0xFFFF, 0xFFFF, 104, 1 },
    { "mt7921e", 0x0B48, 0x7922, 0xFFFF, 0xFFFF, 105, 2 },
    { "mt7921e", 0x14C3, 0x0608, 0xFFFF, 0xFFFF, 107, 2 },
    { "mt7921e", 0x14C3, 0x0616, 0xFFFF, 0xFFFF, 105, 2 },
    { "mt7921e", 0x14C3, 0x7920, 0xFFFF, 0xFFFF, 109, 2 },
    { "mt7921e", 0x14C3, 0x7922, 0xFFFF, 0xFFFF, 105, 2 },
    { "mt7921e", 0x14C3, 0x7961, 0xFFFF, 0xFFFF, 107, 2 },
    { "mt7925", 0x14C3, 0x0717, 0xFFFF, 0xFFFF, 111, 2 },
    { "mt7925", 0x14C3, 0x7925, 0xFFFF, 0xFFFF, 111, 2 },
    { "nouveau", 0x10DE, 0x2F58, 0xFFFF, 0xFFFF, 113, 3 },
    { "r8169", 0x0001, 0x8168, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x2502, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x2600, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x3000, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8125, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8126, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8129, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8136, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8161, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8162, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8167, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8168, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10EC, 0x8169, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x10FF, 0x8168, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x1186, 0x4300, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x1186, 0x4302, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x1259, 0xC107, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x16EC, 0x0116, 0xFFFF, 0xFFFF, 116, 23 },
    { "r8169", 0x1737, 0x1032, 0xFFFF, 0xFFFF, 116, 23 },
    { "rtw89", 0x10EC, 0xB852, 0xFFFF, 0xFFFF, 139, 1 },
    { "rtw89", 0x10EC, 0xB85B, 0xFFFF, 0xFFFF, 139, 1 },
    { "rtw89", 0x10EC, 0xC852, 0xFFFF, 0xFFFF, 140, 1 },
    { "tg3", 0x106B, 0x1645, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x10CF, 0x11A2, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x1148, 0x4400, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x1148, 0x4500, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1600, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1601, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1641, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1642, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1643, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1644, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1645, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1646, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1647, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1648, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1649, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x164D, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1653, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1654, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1655, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1656, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1657, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1659, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x165A, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x165B, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x165D, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x165E, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x165F, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1665, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1668, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1669, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x166A, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x166B, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x166E, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1672, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1673, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1674, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1676, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1677, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1678, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1679, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x167A, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x167B, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x167D, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x167E, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x167F, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1680, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1681, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1682, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1683, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1684, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1686, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1687, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1688, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1689, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1690, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1691, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1692, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1693, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1694, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1696, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1698, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1699, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x169A, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x169B, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x169C, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x169D, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16A0, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16A6, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16A7, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16A8, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B0, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B1, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B2, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B3, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B4, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B5, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B6, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16B7, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16C6, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16C7, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16DD, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16F3, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16F7, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16FD, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x16FE, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x170D, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x170E, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1712, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x14E4, 0x1713, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x173B, 0x03E8, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x173B, 0x03E9, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x173B, 0x03EA, 0xFFFF, 0xFFFF, 141, 4 },
    { "tg3", 0x173B, 0x03EB, 0xFFFF, 0xFFFF, 141, 4 },
    { "btusb", 0x8087, 0x0036, 0xFFFF, 0xFFFF, 145, 2 },
};

static const int lg_fw_blob_n = 132;
static const int lg_fw_dev_n = 644;
// shared by every wifi family (cfg80211 asks for both).
static const int lg_fw_regdb = 125;
static const int lg_fw_regdb_p7s = 126;

// r8152 usb net patch files: fetched for the USB ethernet driver.
static const uint16_t lg_fw_r8152[] = {
    118, 119, 120, 121, 122, 123, 124,
};
static const int lg_fw_r8152_n = 7;

// end of file.
