import argparse
import hashlib
from pathlib import Path
import shutil
import tempfile
import urllib.request

REVISION = '4d3d475137039e03424a6fe91c36310396b6290a'
FILES = {
    "stt/ggml-base-q8_0.bin": "c577b9a86e7e048a0b7eada054f4dd79a56bbfa911fbdacf900ac5b567cbb7d9",
    "stt/ggml-silero-v6.2.0.bin": "2aa269b785eeb53a82983a20501ddf7c1d9c48e33ab63a41391ac6c9f7fb6987",
    "vits/spoken-players-en/bloodelf_female/model.onnx": "667c2ffc0045a41fa7bb812e46884aea9d4b4633533b695241b4566d908b16af",
    "vits/spoken-players-en/bloodelf_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/bloodelf_female/voice.json": "5d5ac479924824b691d18f3ea7d4f9e926e1269133723ad3322d24f9e17e560e",
    "vits/spoken-players-en/bloodelf_male/model.onnx": "3319184f764046081b4bd6b954940b6921e7f9dab0e199117aa507e7622741c5",
    "vits/spoken-players-en/bloodelf_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/bloodelf_male/voice.json": "52c78b48974f153b64264f9520670fc23d3440b717a863847707aa1b5376afa1",
    "vits/spoken-players-en/darkiron_female/model.onnx": "934e87ab7fb61045683d504983f430a74d9607d2668d7e71f2829445b18aaaaa",
    "vits/spoken-players-en/darkiron_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/darkiron_female/voice.json": "dc710d0b816d5a6241eedb538a97358a69e02411589089ecfeb6167c4ace4283",
    "vits/spoken-players-en/darkiron_male/model.onnx": "2a46bcaeabbab574f1694265ac479b3a1c546757e7962888cbb5b6593d05883e",
    "vits/spoken-players-en/darkiron_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/darkiron_male/voice.json": "8bc14cbca93a190f7e8f41a2ed63e8b956d97e2f9618c69cb11da1d35328da0e",
    "vits/spoken-players-en/dracthyr_female/model.onnx": "4412e043e318bbb4453bea1e308913de179b8132b72be4f7a7d343649f1e7abe",
    "vits/spoken-players-en/dracthyr_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/dracthyr_female/voice.json": "6935d575daef4832a507c99dc719733364dcc9c303ddd9072d40a9ec488f3f0b",
    "vits/spoken-players-en/dracthyr_male/model.onnx": "c62dddc7a85214bad366781f224e4c6bd5b69637f5d2b5c3a732b284a772d2a3",
    "vits/spoken-players-en/dracthyr_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/dracthyr_male/voice.json": "5ff3038aa8707a9a9fad209bef6421e4f16b97a1639bd8e4fc6a9a8c7d537e38",
    "vits/spoken-players-en/draenei_female/model.onnx": "f38e5642592cc461d62b8a21ca1272bd552907a5998e13b4b7d4d180075fb10b",
    "vits/spoken-players-en/draenei_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/draenei_female/voice.json": "47f33656ed9c8aa1b72bd29715fb0a0e53d0651f167a9e99e241a61248868c8f",
    "vits/spoken-players-en/draenei_male/model.onnx": "3b8d0790768738bdd496f3164ba59cb8040652bc90c177fd71e75579c64840ce",
    "vits/spoken-players-en/draenei_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/draenei_male/voice.json": "47b4cdbbe3f6e5cfb2098ad6d3a6d42d9d269857525f41e93061122ea70201b5",
    "vits/spoken-players-en/dwarf_female/model.onnx": "965dc2114492364b24e47ae23bc2c7fc92642464f0af2520b274d32ec2a1cb89",
    "vits/spoken-players-en/dwarf_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/dwarf_female/voice.json": "5e725cc0ae591a58969b43db073e4e1e9e80ef13dea29949efc5a419e82eb09f",
    "vits/spoken-players-en/dwarf_male/model.onnx": "8e7287cc9f7e8b2a19012209202b65d1030fe490bdf587b986f9358a5a325163",
    "vits/spoken-players-en/dwarf_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/dwarf_male/voice.json": "8a75c1f12d39de868fccc9b28939ca8a9f91dfa8035eb58ce432b8963b3a668e",
    "vits/spoken-players-en/earthen_female/model.onnx": "167fdbb668bb7c93612f9534da7fd18a2cc30ef7371a4d55b98cb93d87f638d1",
    "vits/spoken-players-en/earthen_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/earthen_female/voice.json": "b097cba691694cdde1cd7ba41c2c0a904dc8c805686f4380401f40f9c9faaa22",
    "vits/spoken-players-en/earthen_male/model.onnx": "92314ce691b0bcd4d0647fefbdbe99e1606721679ee7a4dbccee82610d77f563",
    "vits/spoken-players-en/earthen_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/earthen_male/voice.json": "4242bc6c7fceb7865a85e8b189f13616a4cc8774f1781318478fb909e4bcaa0b",
    "vits/spoken-players-en/gnome_female/model.onnx": "268a5ab255d3f6570b3ed9eac3bce8b48fd216720e310356164441de63a7b9df",
    "vits/spoken-players-en/gnome_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/gnome_female/voice.json": "4f0e35d0598280653cae9c51ecd019f32369adefa452997a73d8b1c7cf520f8f",
    "vits/spoken-players-en/gnome_male/model.onnx": "bca6ef13c97630f6b6976558d5d2b289b4e52fad015d23ae0cf39a577e217f2c",
    "vits/spoken-players-en/gnome_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/gnome_male/voice.json": "32f791a20b73afb66186ae7e8502c2a5a7385c325100f20df3dc93cbc7820084",
    "vits/spoken-players-en/goblin_female/model.onnx": "749a484bca8a991c549488ecf7da21fd66c641c6f45d2aae73a544006a187cff",
    "vits/spoken-players-en/goblin_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/goblin_female/voice.json": "e4d620c78a70d827b9f8010e7e6e11fa210d8b1f053df9b816059cbc56665a44",
    "vits/spoken-players-en/goblin_male/model.onnx": "10e95763e629611a5b9445d4e06f6c7605a65a5ea6f5f22d74338944e54ea7d0",
    "vits/spoken-players-en/goblin_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/goblin_male/voice.json": "63e19e8b90950f91e3d5029161e0079d680fff86ad1172ec958315752774e81f",
    "vits/spoken-players-en/human_female/model.onnx": "2f2a56a337b70e8ad6725eb7b5c0257f9e41a6f614a8b50464d1fc1e15c0d04b",
    "vits/spoken-players-en/human_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/human_female/voice.json": "b853e86e86d836318205a8b8b94ad55072a9df9baec8d8b22295a7436d021197",
    "vits/spoken-players-en/human_male/model.onnx": "9a035c0194a85560504d3e67bab528fd1061d9056eee9fd08c7413d7a8d8f59b",
    "vits/spoken-players-en/human_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/human_male/voice.json": "3b14ba62a728306a3325daa0ff73cf7a848a2ed64d16e637aae4e98834a54812",
    "vits/spoken-players-en/kultiran_female/model.onnx": "efa10a99edbb6d7fc2e589d309c5b484813a289e04bfe1b0be2aa0086f019369",
    "vits/spoken-players-en/kultiran_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/kultiran_female/voice.json": "4c49d4acac50a9df0266a034166ba14c85f94b7af249825d1df425f2cd2048c3",
    "vits/spoken-players-en/kultiran_male/model.onnx": "b4bb69100fc65c7cf3cceaad3bbbcd4d14b870e36779b246ceeefd6a451fc7a3",
    "vits/spoken-players-en/kultiran_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/kultiran_male/voice.json": "18e5b8dc5301305e80c2b02ff15de9c2cc95dbd71941c3aeb8beeb27787b9d10",
    "vits/spoken-players-en/leaders/model.onnx": "e17dbb31680809e9ffdb7411a849e671c6c82dede3be2081d579bc9b95dde319",
    "vits/spoken-players-en/leaders/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/leaders/voice.json": "74865d30920dd32b779980c97b59347b6baa6a0c87a1098ca017b2257ed7ffc7",
    "vits/spoken-players-en/mechagnome_female/model.onnx": "74d001f500422abcc0053550b3ea79b6bd5069b0570ee5a0f8713c0ee0f458af",
    "vits/spoken-players-en/mechagnome_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/mechagnome_female/voice.json": "647e14227982cb2a7788703dd440106a7202f71e195bed43a8bf4d96d21ed208",
    "vits/spoken-players-en/mechagnome_male/model.onnx": "74040181aa4ad49c3ca25fea0a4c1414fc55ff2dd4a6ba217c12c4caed1f8721",
    "vits/spoken-players-en/mechagnome_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/mechagnome_male/voice.json": "182cca825a3e339c326373b1cdbe9311e955abf3292927680bf47fbe39780820",
    "vits/spoken-players-en/murloc/model.onnx": "199965072ba42d1a7febec859923a7069b8f3d097e43384003982cdc6587d6b9",
    "vits/spoken-players-en/murloc/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/murloc/voice.json": "5496b5164f3d07ff1e0b0cde313ce980147314b97b6fe82e41483b32d9cb9216",
    "vits/spoken-players-en/nightborne_female/model.onnx": "174883ea6cd985809ff6a51e5bdbfbf55a202691e36370bed46fcce26b4da175",
    "vits/spoken-players-en/nightborne_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/nightborne_female/voice.json": "77402e985eb6ddd9a6b327f7784a4dac8a7d52738690bb74a4f85d7b98c3fdd4",
    "vits/spoken-players-en/nightborne_male/model.onnx": "56b97c2440f6fab3f416d7e7c76b4b11447c5d8e5f4706c913e31d3a60d3ea8e",
    "vits/spoken-players-en/nightborne_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/nightborne_male/voice.json": "f781b88af54f7573f717e069f0fc6813e48219b4e6ff0af6aaa2c2ce3ecb8b4c",
    "vits/spoken-players-en/nightelf_female/model.onnx": "d6a7c0821f61ed4e40ad3f3c6ad778a8d22dd85c7ae72def68bd34b89d04c5bf",
    "vits/spoken-players-en/nightelf_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/nightelf_female/voice.json": "65a6448dc75ab4b34dd812891a053097e77b378988c0191a8682b530096fc4d5",
    "vits/spoken-players-en/nightelf_male/model.onnx": "41e38c3176ca962dfc91142a7a2c23241d6d0b3a8a467b8e991c490b9165c2f2",
    "vits/spoken-players-en/nightelf_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/nightelf_male/voice.json": "ef74adce01e6ce2ba17721056b2756e47137937d0b3c9d15bf840f7522170b03",
    "vits/spoken-players-en/orc_female/model.onnx": "34fd4865187d3ef87a022cedfd8c81f548fe7dc91b7bf04abf94280e4bed0c45",
    "vits/spoken-players-en/orc_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/orc_female/voice.json": "2c21af620eb2dd621b593ff28e3f3ad8db1dfb3f81d5fce761d61a8913c5f920",
    "vits/spoken-players-en/orc_male/model.onnx": "92778830f7eb215ac5fd29f9fc36ad6b0169bc0c5883c23136767953feb96f09",
    "vits/spoken-players-en/orc_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/orc_male/voice.json": "1f75e770636b83feb50c7a8a8140b4d9ad388d493fad2f22f1534557af8e56e1",
    "vits/spoken-players-en/pandaren_female/model.onnx": "11d7f3508436480822342269847ba20134aafeb19d100859be80b54401a20717",
    "vits/spoken-players-en/pandaren_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/pandaren_female/voice.json": "958b264222faba419e1421dc67d4185a99491c4a2dfb8a9ea43328a0a02d21b5",
    "vits/spoken-players-en/pandaren_male/model.onnx": "2941bf3d95755362c95c3038a23f21cc041dab3dc69ff69947e7ea0f8bf959c5",
    "vits/spoken-players-en/pandaren_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/pandaren_male/voice.json": "4e01e3657850183149c6fe3d2a8286189aa2e0702363f539c690654cacf9845e",
    "vits/spoken-players-en/skyborne_female/model.onnx": "6f3e3f8e26b33b040f6e7862749f252598a59466ffa18ffd84bc2207e85393af",
    "vits/spoken-players-en/skyborne_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/skyborne_female/voice.json": "276ce8f1ee61ee4ba2e27f53c39b13f37edef543c51f9df6e158445ca669bfbc",
    "vits/spoken-players-en/skyborne_male/model.onnx": "2612368fa92ff41938dc97ef3c5aa0b682e2b482599a7c2c00c9beb0e6eba0c2",
    "vits/spoken-players-en/skyborne_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/skyborne_male/voice.json": "74c8aa44da7c38a6074d54ed12edc793cbec26684b6b48e64b438c25df4d0ebc",
    "vits/spoken-players-en/tauren_female/model.onnx": "000a4f32fc6f4da04fed8f9f1592de6c8e2c0846a3684d7ade2803568d3a717e",
    "vits/spoken-players-en/tauren_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/tauren_female/voice.json": "5cc739a2649a876b5c04cce868e8ccef592aac9fa1f16f251e3125943b26ccfd",
    "vits/spoken-players-en/tauren_male/model.onnx": "5a805abcbf6fd305b8d96753445aaa020ddaa3a8c5d9a7af81614fe0d4d7039d",
    "vits/spoken-players-en/tauren_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/tauren_male/voice.json": "0a179174538f42f1e4fa9e1e3ef43ac8a250b24d36cbbfecbb856e974039b4dc",
    "vits/spoken-players-en/troll_female/model.onnx": "f737df6c1e0e8b32966941e25eaca31593776cbc60021dcb474e038acb76e7f6",
    "vits/spoken-players-en/troll_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/troll_female/voice.json": "e7e8cea3e81028f65d686c09d97b99e8c3ebc2f50c16a9dfc85fe29eb9204098",
    "vits/spoken-players-en/troll_male/model.onnx": "4da4add6331a200fb9b582deff128a566d2c21fbdebc7e94f5dd5b17d9af3559",
    "vits/spoken-players-en/troll_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/troll_male/voice.json": "2c05c73e4b42318df76a5bc5199a3936098f7f5eef9c22fc3d692c6dbea6f48f",
    "vits/spoken-players-en/undead_female/model.onnx": "5d989cb9efc0bff1eb1c6abce728f8d0ef5681c5694f83ffb3b4059591c8b131",
    "vits/spoken-players-en/undead_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/undead_female/voice.json": "8a956ae830898e3992ae8341134c52a7ec4ba3881b075d595c8a92bfc333ca95",
    "vits/spoken-players-en/undead_male/model.onnx": "dd52fe5d7114614f0c865af2c8fb5e58ef102ab53ee25f56353d5c83e8cc0f29",
    "vits/spoken-players-en/undead_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/undead_male/voice.json": "eecbc7ed20ec2d9a62863a323060f3dee7db973e77978c2be791ee8976d2379a",
    "vits/spoken-players-en/voidelf_female/model.onnx": "3593fbe22716b3dc1a4b8f3ace2d8e6c20cf4f2b4c89fa09852da53774693d46",
    "vits/spoken-players-en/voidelf_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/voidelf_female/voice.json": "947940d5e1fb7afedd723a39777d8a98f52ca6da0e2290767e5b526ca847215a",
    "vits/spoken-players-en/voidelf_male/model.onnx": "fd726dd2bf35d52b207e26abeea8260979d40050d5d27625e034db63488fc299",
    "vits/spoken-players-en/voidelf_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/voidelf_male/voice.json": "62778fca29476b43b0c6cbfcbcd4f3e525ad83d4aac1bb1256ece126507c196d",
    "vits/spoken-players-en/vulpera_female/model.onnx": "094ab137c3833f25d4d10072086f5ab4e74909c8d6f31a47fed91df9a2e335f8",
    "vits/spoken-players-en/vulpera_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/vulpera_female/voice.json": "3628e4fb5bbbce9f5152e023fc942a2d96dd8005c41cfef68dc5fc19047ae8b4",
    "vits/spoken-players-en/vulpera_male/model.onnx": "0af6d1bf37bc0eb500a058e1406adbe6282d064945deb6da2d3fa5f95e872b82",
    "vits/spoken-players-en/vulpera_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/vulpera_male/voice.json": "2b9bf85196bff6710878e57199a03548e3978a1216f3d4a442ed2713c38d0e61",
    "vits/spoken-players-en/worgen_female/model.onnx": "6cff376bab25906a5f90517562cd235053f4a2274d15f8d3f09cd77e50876078",
    "vits/spoken-players-en/worgen_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/worgen_female/voice.json": "78e0aaf2dd05e4f52f6ebdff109f2f107f35a4a8ad4c7d101efa9dd02a8c00f0",
    "vits/spoken-players-en/worgen_male/model.onnx": "d3f70b923f250f3716a8c3524da2a3a35b7e7c7b3682c5cabca177970c6cad28",
    "vits/spoken-players-en/worgen_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/worgen_male/voice.json": "002a3c8aeabf054d39a25d7864a1c8b19c917b460370c1316d60314adb199753",
    "vits/spoken-players-en/zandalari_female/model.onnx": "71189e2290fd795e9cb171afdbf5704183c478378b88da85b7bbb1db79afe841",
    "vits/spoken-players-en/zandalari_female/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/zandalari_female/voice.json": "af090af94b6b42a2ddd2078395d68ce66c96e0d1ef3481af59af7bb8788fed03",
    "vits/spoken-players-en/zandalari_male/model.onnx": "dbc7a38fe37971673218359ac2c0d0624cc28f11c03c2ebbc16a1855957b54e3",
    "vits/spoken-players-en/zandalari_male/tokens.txt": "e8a50ae0c75612d18cfcf3f90800dca79f961e3ed97f9574f3535194469187fd",
    "vits/spoken-players-en/zandalari_male/voice.json": "6d464e447267a93178d45b2335b5e50599341e14cb4d69f1e1388f4b4dbfa90a"
}

def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()

def main():
    parser = argparse.ArgumentParser(description='Verify server voice files offline by default.')
    parser.add_argument('server', type=Path)
    parser.add_argument('--download-after-rights-confirmed', action='store_true')
    args = parser.parse_args()
    root = args.server.resolve(strict=True) / 'voice_models'
    for name, expected in FILES.items():
        dest = root / name
        if dest.exists():
            if digest(dest) != expected:
                raise SystemExit(f'Unexpected file, left unchanged: {dest}')
            continue
        if not args.download_after_rights_confirmed:
            raise SystemExit(f'Missing: {dest}')
        if name.startswith('stt/'):
            repo = 'ggml-org/whisper-vad' if 'silero' in name else 'ggerganov/whisper.cpp'
            url = f'https://huggingface.co/{repo}/resolve/main/{dest.name}'
        else:
            rel = name.split('/', 2)[2]
            url = f'https://huggingface.co/sahnetee/spoken-players/resolve/{REVISION}/{rel}'
        dest.parent.mkdir(parents=True, exist_ok=True)
        print('Downloading', name, flush=True)
        with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
            part = Path(tmp) / 'download'
            with urllib.request.urlopen(url, timeout=120) as response, part.open('wb') as out:
                shutil.copyfileobj(response, out)
            if digest(part) != expected:
                raise SystemExit(f'SHA-256 mismatch: {name}')
            part.replace(dest)
    print('Verified 144 English Piper files and 2 speech recognition files.')

if __name__ == '__main__':
    main()
