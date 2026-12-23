# Prison Life skins

Skins that Rave can download on demand from the repository. Every weapon has its own folder (`m4a1`, `m9`, `remington`, `ak47`, `mp5`, `revolver`, `taser`, `c4`) and every skin (or set of colors that share one model) has its own folder inside it, for example `ak47/oni-vandal/`.

A skin folder holds:

- `<Skin>.png`, the texture, at most 1024 px per side. Models with several materials get one combined texture.
- `<Skin>.mesh`, the model in the Roblox mesh format `version 2.00`, losslessly compressed with `RVD1` + raw deflate (several colors of the same model share one `.mesh`).
- `source\` with the original files the skin was made from (`.obj`, `.glb`, `.fbx`, `.png`), local only, not in git.
- `textures\` with extracted texture maps (diffuse, normal and so on), local only, not in git.

The current skins:

- by iitkenny: Dark Purple (M4A1, `m4a1/dark-purple`), Desert Eagle (M9, `m9/desert-eagle`), Silver (Remington 870, `remington/silver`), Silver (AK-47, `ak47/silver`), Oni Vandal Red/White/Black/Green (AK-47, `ak47/oni-vandal`), Black/Gold/Silver (Revolver, `revolver/black-gold-silver`).
- VALORANT skins (community made replicas, the designs belong to Riot Games): Forsaken Vandal White, Gaia Vandal Red, Prelude Vandal Purple, Reaver Vandal Purple (AK-47), Arcane Sheriff, Rogue Bandit (Revolver), Oni Bucky (Remington 870).
- Counter-Strike 2 models (Valve): CS2 AK-47 (`ak47/ak47-counter-strike-2`), CS2 M4A4 and CS2 M4A1-S (`m4a1/m4a4-counter-strike-2`, `m4a1/m4a1s-counter-strike-2`), CS2 C4 (`c4/bomb-c4-explosive-model-cs2`).
- Community models: Pixel Bomb (`c4/counter-strike-pixel-bomb`).

`skins/source/` still holds `awp kenny.obj` and `m4 vaporwave kenny.obj`, which came without textures and are not listed in `games.json`.

To add a new downloadable skin:

1. Make a folder for it under the weapon and put the source files into its `source\`.
2. Convert the model to a `.mesh` (compress with `RVD1` + 4-byte LE uncompressed size + raw deflate) and the texture to a `.png`.
3. Add an entry to `skins` of Prison Life in `games/games.json` with `url`, `size`, `sha256` (and optional `meshUrl`, `meshSize`, `meshSha256`) pointing to `https://raw.githubusercontent.com/elistrrdev/Rave/main/games/...`.

Skins that are not listed can simply be dropped into `%LOCALAPPDATA%\Rave\Skins\Prison Life\<weapon>\` (the SKINS FOLDER button in Rave opens it). They show up in Rave right away as "Your skin". Those are textures only and have to use the same layout as the original texture of that weapon (see `../textures`).