SoulsCombatBalance
==================
SKSE plugin for Skyrim that changes combat damage:
- Damage you deal (weapons, arrows AND spells): multiplied by a value you choose.
- Damage you receive: a base value for everything (including traps and the environment),
  and a separate final multiplier per enemy type (humanoids and draugr, dragons, animals,
  etc.) for everything that enemy does to you: weapons, claws, bites, arrows, spells and
  dragon breath.
- Enemies are matched by keywords, actor names or races, so you can create your own categories.
- Optional in-game menu (needs SKSE Menu Framework): edit every value live and see which
  category the last enemy that hit you belongs to.
All values are in SoulsCombatBalance.ini, created automatically on first run.
Made for the normal difficulty (Adept).

Copyright (C) 2026 JuAnM1712

SOURCE CODE
-----------
The complete source code is available at:
https://github.com/JuAnM1712/SoulsCombatBalance

LICENSE
-------
This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

The full license text is in LICENSE.txt. You can also read it at:
https://www.gnu.org/licenses/gpl-3.0.html

THIRD-PARTY SOFTWARE
--------------------
See THIRD_PARTY_NOTICES.txt (CommonLibSSE-NG, SKSE Menu Framework, SKSE).

REQUIREMENTS
------------
- SKSE64
- Address Library for SKSE Plugins
- SKSE Menu Framework (optional, only for the in-game menu)
