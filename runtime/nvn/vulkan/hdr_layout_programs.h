#pragma once

// Shader pairs from shd_layout.wishp, sorted by fragment hash then vertex hash.
// Only the font, window, icon and number families participate in ordinary HUD
// blending. Texture composites, masks and fullscreen effects have separate rules.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline bool hdr_layout_program(uint64_t vs, uint64_t fs) {
    static const struct { uint64_t fs, vs; } programs[] = {
        {0x0172e11eb2baad89ull, 0x4b3b3a1f21c39f9full}, // layNum
        {0x0172e11eb2baad89ull, 0xc5200d21cf226a7dull}, // layNum
        {0x0172e11eb2baad89ull, 0xcfa83c143abb5efcull}, // layNum
        {0x0172e11eb2baad89ull, 0xdf93c469c8804fbdull}, // layNum
        {0x01d12398c94b9eefull, 0x175dbd2c9a07c177ull}, // layFont
        {0x01d12398c94b9eefull, 0x1ab787fcb8842a77ull}, // layFont
        {0x01d12398c94b9eefull, 0x25be245121ad3776ull}, // layFont
        {0x01d12398c94b9eefull, 0xdba8049c0e8498cdull}, // layFont
        {0x0bd4dc31e38384b8ull, 0x83c5dd84a72ed275ull}, // layIcon
        {0x0bd4dc31e38384b8ull, 0xf10cf6cb145ba172ull}, // layIcon
        {0x15a28cbb691dc5edull, 0x5b843970643884e8ull}, // layWin
        {0x15a28cbb691dc5edull, 0x5e46432a17b6c710ull}, // layWin
        {0x15a28cbb691dc5edull, 0xa8b3b64a217120a1ull}, // layWin
        {0x15a28cbb691dc5edull, 0xefade2bdd1fcb42cull}, // layWin
        {0x17931445cbf264b8ull, 0x705232f4163252c4ull}, // layNum
        {0x17931445cbf264b8ull, 0xf7db19ca908e4da8ull}, // layNum
        {0x1f63a757bc6bc966ull, 0x674dcb81e4203c1bull}, // layIcon
        {0x1f63a757bc6bc966ull, 0x8823e65ea3f2d5f5ull}, // layIcon
        {0x20306e2b437607f4ull, 0x28f49683d6793634ull}, // layIcon
        {0x20306e2b437607f4ull, 0x634bfefeb2a848d6ull}, // layIcon
        {0x2e02d896bf7607f4ull, 0x0c2f13e52b75c3eeull}, // layWin
        {0x2e02d896bf7607f4ull, 0x7eebbedf37618a56ull}, // layWin
        {0x44ad3eb37ce64005ull, 0x57f060211ddbe3f1ull}, // layFont
        {0x44ad3eb37ce64005ull, 0xc5f0a8cc2bb879f0ull}, // layFont
        {0x45ccbe0f3e1edc87ull, 0x08623cb4169acd95ull}, // layFont
        {0x45ccbe0f3e1edc87ull, 0x3af0770c1a6f71afull}, // layFont
        {0x45ccbe0f3e1edc87ull, 0xc93135c2b3147bdaull}, // layFont
        {0x45ccbe0f3e1edc87ull, 0xebabf577426310baull}, // layFont
        {0x557cbb2790224be8ull, 0x5a4531292e2d92c4ull}, // layFont
        {0x557cbb2790224be8ull, 0xd48f052f114f0855ull}, // layFont
        {0x5708f8166d062e0full, 0x67796ff73e15e5a0ull}, // layWin
        {0x5708f8166d062e0full, 0xc175af6ad7053475ull}, // layWin
        {0x5708f8166d062e0full, 0xe4f4b1a975694d7full}, // layWin
        {0x5708f8166d062e0full, 0xee3a3b335bb4dbfdull}, // layWin
        {0x5fdc409bcf24f61dull, 0x19ca68bbef3c8900ull}, // layFont
        {0x5fdc409bcf24f61dull, 0xfa97c3fb24f1d081ull}, // layFont
        {0x68b58bf339062e0full, 0x53c1d2ec351464cbull}, // layIcon
        {0x68b58bf339062e0full, 0xacc9d8723626199aull}, // layIcon
        {0x68b58bf339062e0full, 0xd8ae55dd303ca360ull}, // layIcon
        {0x68b58bf339062e0full, 0xf66b9c988c04dafdull}, // layIcon
        {0x812497dfe06794eaull, 0x4588070474fed7c6ull}, // layNum
        {0x812497dfe06794eaull, 0x4b095f8b01bc2e21ull}, // layNum
        {0x812497dfe06794eaull, 0x9f576f4962b1c4f3ull}, // layNum
        {0x812497dfe06794eaull, 0xe99e34a39ae8a4baull}, // layNum
        {0x88c92a492a11190aull, 0x050e8e7db107ec98ull}, // layFont
        {0x88c92a492a11190aull, 0x57241ef334c5990bull}, // layFont
        {0x88c92a492a11190aull, 0x9787013f9c5eec76ull}, // layFont
        {0x88c92a492a11190aull, 0xf7f506399c4d4d8cull}, // layFont
        {0x8cb487e7c14cf9bbull, 0x175dbd2c9a07c177ull}, // layFont
        {0x8cb487e7c14cf9bbull, 0x1ab787fcb8842a77ull}, // layFont
        {0x8cb487e7c14cf9bbull, 0x25be245121ad3776ull}, // layFont
        {0x8cb487e7c14cf9bbull, 0xdba8049c0e8498cdull}, // layFont
        {0x9762fcd2a5dfcd89ull, 0x941236cb0586a34aull}, // layIcon
        {0x9762fcd2a5dfcd89ull, 0xca37dde9d9068e25ull}, // layIcon
        {0x9762fcd2a5dfcd89ull, 0xee86bff5c43ed053ull}, // layIcon
        {0x9762fcd2a5dfcd89ull, 0xf361f0f7460ee13bull}, // layIcon
        {0x97e1308de2492804ull, 0x267b823131c83a9aull}, // layFont
        {0x97e1308de2492804ull, 0xee94340052c4a5aaull}, // layFont
        {0x9a77313bb0797fe4ull, 0x81d78013850c5836ull}, // layWin
        {0x9a77313bb0797fe4ull, 0xcc15249ac47d73c0ull}, // layWin
        {0xa273bfef2c460957ull, 0x307975e81b67f5dbull}, // layFont
        {0xa273bfef2c460957ull, 0x3fca228d761e6df0ull}, // layFont
        {0xa273bfef2c460957ull, 0x6e9cb8abbdb6526aull}, // layFont
        {0xa273bfef2c460957ull, 0x730bcea28ffd0df8ull}, // layFont
        {0xa32a4edd9f8384b8ull, 0x3da3a713eb513b81ull}, // layWin
        {0xa32a4edd9f8384b8ull, 0x64cf52e90ba03616ull}, // layWin
        {0xa48639c76a198d9dull, 0x57f060211ddbe3f1ull}, // layFont
        {0xa48639c76a198d9dull, 0xc5f0a8cc2bb879f0ull}, // layFont
        {0xb46dac89bce794eaull, 0x6a95c8c71682f2bfull}, // layIcon
        {0xb46dac89bce794eaull, 0x6bb1a372ec2302d5ull}, // layIcon
        {0xb46dac89bce794eaull, 0x8035ea9b9af67e59ull}, // layIcon
        {0xb46dac89bce794eaull, 0x8253f51f7a04a52bull}, // layIcon
        {0xbc637da681dfcd89ull, 0x7d5fe3fd9eb854ecull}, // layWin
        {0xbc637da681dfcd89ull, 0x81afa89489363669ull}, // layWin
        {0xbc637da681dfcd89ull, 0x9140c9db37792bc6ull}, // layWin
        {0xbc637da681dfcd89ull, 0xd3e10be7bd6e9760ull}, // layWin
        {0xc2ef403028d9c7c0ull, 0x5a4531292e2d92c4ull}, // layFont
        {0xc2ef403028d9c7c0ull, 0xd48f052f114f0855ull}, // layFont
        {0xc477b65d56c14094ull, 0x5a4531292e2d92c4ull}, // layFont
        {0xc477b65d56c14094ull, 0xd48f052f114f0855ull}, // layFont
        {0xccc3653e158b51c9ull, 0x175dbd2c9a07c177ull}, // layFont
        {0xccc3653e158b51c9ull, 0x1ab787fcb8842a77ull}, // layFont
        {0xccc3653e158b51c9ull, 0x25be245121ad3776ull}, // layFont
        {0xccc3653e158b51c9ull, 0xdba8049c0e8498cdull}, // layFont
        {0xd2392e7d5e015705ull, 0x08623cb4169acd95ull}, // layFont
        {0xd2392e7d5e015705ull, 0x3af0770c1a6f71afull}, // layFont
        {0xd2392e7d5e015705ull, 0xc93135c2b3147bdaull}, // layFont
        {0xd2392e7d5e015705ull, 0xebabf577426310baull}, // layFont
        {0xd78066c4806bc966ull, 0x166f1669f7661e95ull}, // layWin
        {0xd78066c4806bc966ull, 0x7cd57db517a82e72ull}, // layWin
        {0xe306e8d82c797fe4ull, 0x4fc8fb32ce0e7f7eull}, // layIcon
        {0xe306e8d82c797fe4ull, 0xce27e5db39c3a886ull}, // layIcon
        {0xe3e86ad310e794eaull, 0x6dbaf6fbdf604662ull}, // layWin
        {0xe3e86ad310e794eaull, 0x7cf71f66f8fc337eull}, // layWin
        {0xe3e86ad310e794eaull, 0x8e3938cf412e726full}, // layWin
        {0xe3e86ad310e794eaull, 0xf39db69c7fec4b72ull}, // layWin
        {0xe7e82b2c2d1dc5edull, 0x49a62ee1e31c15afull}, // layIcon
        {0xe7e82b2c2d1dc5edull, 0x85507641a481471aull}, // layIcon
        {0xe7e82b2c2d1dc5edull, 0xd376bd0474550faeull}, // layIcon
        {0xe7e82b2c2d1dc5edull, 0xfe77504db10d852cull}, // layIcon
        {0xee750ce443935fe4ull, 0x499be39dfb5a1997ull}, // layNum
        {0xee750ce443935fe4ull, 0x5568ea90e70fad59ull}, // layNum
    };
    size_t lo = 0, hi = sizeof programs / sizeof programs[0];
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (programs[mid].fs == fs && programs[mid].vs == vs) return true;
        if (programs[mid].fs < fs || (programs[mid].fs == fs && programs[mid].vs < vs))
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}
