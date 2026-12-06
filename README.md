# Open Catwheel display

The purpose of this device is to subscribe to MQTT messages and publish them on attached display, which is currently an e-paper screen.
The primary design goal is to achieve minimum power usage and keep project last for several years on 3xAAA batteries.

nRF54L15 chip is used on with Minew ME54BS01-nRF54L15 module.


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
