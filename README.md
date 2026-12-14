# Open Catwheel display

The purpose of this device is to subscribe to MQTT messages and publish them on attached display, which is currently an e-paper screen.
The primary design goal is to achieve minimum power usage and keep project last for several years on 3xAAA batteries.

nRF54L15 chip is used on with Minew ME54BS01-nRF54L15 module.

Power is one TPS7A0533PDBZR LDO feeding both the module and the e-paper HAT.
The HAT's own rail is switched off between draws -- RST is its power switch --
which is most of what makes the idle current ~40 µA. See
[docs/HARDWARE.md](docs/HARDWARE.md) for the wiring and
[docs/schematics/](docs/schematics/) for the drawings.

![The whole device: cells, the one LDO, the module, the HAT, the panel, and where Home Assistant sits](docs/schematics/system.svg)

It is the display half of the open-catwheel pair: the wheel device
([open_catwheel](../open_catwheel)) publishes `catwheel/state` over MQTT,
Home Assistant repopulates it as a dashboard payload on
`homeassistant/sensor/catwheel/display`, and this device renders each
cat's average weight and step counts on e-paper. Mounted next to the
wheel it is the at-a-glance view of the cats' workouts -- no walking over
to the HA panel, no waking a tablet.


## OTA

To update:
```
~/go/bin/mcumgr --conntype udp --connstring=[fdde:ad00:beef::4]:1337 image upload ./foo.bin
```
Then confirm:

```
~/go/bin/mcumgr --conntype udp --connstring=[fdde:ad00:beef::4]:1337 image confirm 46ee8dd9107a71aaf828c3a8030e247ad387d993999aa93a1b4af5411466c8c4
```

Finally, reset:

```
~/go/bin/mcumgr --conntype udp --connstring=[fdde:ad00:beef::4]:1337 reset
```
