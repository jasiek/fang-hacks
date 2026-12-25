# Install fangd on a XiaoFang camera

Runs from a microSD card. Needs no Xiaomi app or account, and writes nothing to the camera's own memory: take the card out and the camera is as it was.

## Check first

- **Camera:** first-generation XiaoFang (small white cube, model iSC5). The XiaoFang 1S looks almost the same and does **not** work.
- **Firmware:** 3.0.3.56 or older. Newer versions are reported not to start anything from the card.
- **Card:** microSD, 32 GB or smaller. Everything on it is erased if you flash the image.
- **Wi-Fi:** 2.4 GHz, WPA2 or open.

## Install

1. **Download** from the project's Releases page:
   - `xiaofang-fangd-VERSION.img.zip` to flash the card (simplest), or
   - `xiaofang-fangd-VERSION-files.zip` to copy onto a card that is already FAT32 with a single partition.
2. **Prepare the card.**
   - Flash: open the `.img.zip` in [balenaEtcher](https://etcher.balena.io) and choose the card. Then take the card out and put it back in.
   - Copy: unzip, and put the **contents** in the top folder of the card, so that `snx_autorun.sh` is not inside another folder.
3. **Set the Wi-Fi.** Open `wifi.txt` on the card in a text editor, fill in the two lines and save:
   ```
   SSID=your network
   PASSWORD=your password
   ```
4. **Eject the card**, put it in the camera while the camera is unplugged, and plug the camera in.
5. **Wait for the light.** It takes 1 to 3 minutes.

   | Light | Meaning |
   |---|---|
   | Blue, blinking | Connecting to Wi-Fi |
   | Blue, steady | Ready |
   | Orange, steady after blinking | No Wi-Fi: `status.txt` on the card says why |

6. **Open `http://xiaofang.local/`**. If your device does not find that name, look for the camera's address in your router's device list,
   or unplug the camera and read `status.txt` on the card. Then open `http://ADDRESS/`.
7. **Set a password** under **System**. Until then, anyone on your network can watch.

## Use

| What | Address |
|---|---|
| Web page | `http://ADDRESS/` |
| RTSP, 1920x1080 | `rtsp://ADDRESS/main` |
| RTSP, 960x540 | `rtsp://ADDRESS/sub` |
| Picture | `http://ADDRESS/snapshot.jpg` |

The password applies to all of them.

## Home Assistant

1. Open **Settings → Devices & services → Add integration** and choose **ONVIF**.
2. Leave **Search automatically** on. After about 10 seconds, choose `xiaofang` (or the name you gave the camera).
3. Type in the user name and password from the **System** page. Leave both empty if you have not set a password.

- **The camera is not in the list:** choose the manual entry, with the camera's address and port 80. The search only works if Home Assistant is in the same network as the camera.
- **It was added, but there is no picture:** the password is wrong. Home Assistant does not notice that while adding. Delete the entry and add it again.
- **The smaller stream** is there too, but switched off: look under the device's disabled entities.
- The buttons **Reboot** and **Set System Date and Time** do nothing on this camera.

## If something is wrong

- **`status.txt` never appears on the card:** the camera did not run the card. Check that `snx_autorun.sh` is in the top folder and the card is FAT32. Otherwise the firmware is probably too new. [xiaofang-free describes a downgrade](https://github.com/erisfernandes/xiaofang-free/blob/main/INSTALL.md#downgrade-the-firmware-to-303056). Not tested by this project, and a power cut during it can break the camera for good.
- **Wrong Wi-Fi password, or a new router:** fill in `wifi.txt` again. The camera empties it after reading.
- **Forgot the page password:** delete the two lines starting with `auth.` in `fangd/fangd.conf` on the card.
- **Still stuck:** `fangd/boot.log` on the card records the last start.

## Update

Copy `fangd/fangd` and `snx_autorun.sh` from the new `-files.zip` over the old ones. Settings and Wi-Fi stay. Flashing the image again erases them.

## Uninstall

Unplug the camera and take the card out.

## Security

- The Wi-Fi password is stored readable on the card, in `fangd/wpa_supplicant.conf`.
- The web page and RTSP are not encrypted, and the camera's Linux is from 2010. Never open a port to it from the internet.
- The card starts no SSH, telnet or FTP.
