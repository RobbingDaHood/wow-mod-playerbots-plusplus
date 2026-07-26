# mod-party

`mod-party` provides `.party tank`, `.party healer`, and `.party dps` shortcuts
for creating a playerbot party. The command argument describes the player's
role; configured bots fill the other party slots.

## Configuration

The active configuration is:

```text
env/dist/etc/modules/mod_party.conf
```

The distributed template is:

```text
modules/mod-party/conf/mod_party.conf.dist
```

Each role contains an ordered list of bot definitions numbered from `Bot1`.
Add `Bot5`, `Bot6`, and so on to allow larger parties. `Class` is passed to the
existing `.playerbots bot addclass` command. `Commands` is an ordered list of
whispers sent from the player to that bot after it finishes logging in.

Use `||` between messages:

```ini
Party.dps.Bot1.Class = paladin
Party.dps.Bot1.Commands = talents spec prot pve || co +tank,+tank assist || nc +follow
```

The action delay defaults to 250 ms and the bot login timeout defaults to 30
seconds. A failed or timed-out bot stops the party build and reports the reason
to the player. Only one party build may run for a player at a time.

Changes to the party definitions take effect after restarting the worldserver.

## Party sizes

The optional size includes the player:

```text
.party dps      # default size 5
.party dps 1   # no bots
.party dps 2   # player plus Bot1
.party dps 4   # player plus Bot1 through Bot3
```

The maximum size is calculated from the selected role's configured bot count,
so it is not fixed at five. An oversized request reports the configured
maximum. Invalid sizes, negative values, and extra arguments are rejected
without creating bots.

## Recommended defaults

The included defaults use the premade Playerbots WotLK specs:

- `.party tank`: disc priest healer, frostfire mage, combat rogue, and MM hunter.
- `.party healer`: prot warrior tank, frostfire mage, combat rogue, and destro warlock.
- `.party dps`: prot paladin tank, disc priest healer, frostfire mage, and combat rogue.

The configured `co` commands add role behavior such as tanking, healing,
threat management for DPS, following, avoiding area effects, and positioning
behind targets. They remain ordinary whispers, so the templates can be changed
without recompiling the module.
