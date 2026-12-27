# Apple ID and App Store credentials

## App Store on the phone

1. Open the App Store, tap the account button and sign in on Apple's own page. The first time, the page can take a few minutes to
   appear.
2. Tap Get on an app. Downloads are made by a separate tool, so a second window asks for the same Apple ID **once**. That window is
   ours, not Apple's.
3. Protected apps need `enrollment.snapshot`, made once on your own Mac (below). Add it on the account page: **Decryption Key >
   Choose File**. The same row replaces or resets it. A key built into the image works too.

> [!WARNING]
> The phone makes its own device codes for the sign-in and describes itself to Apple as a Mac, so your device list may show a
> MacBook. Apple does not support this, and nobody can promise that it is without risk for the account. Use a spare Apple ID if
> losing access to your main one would hurt, and do not repeat a sign-in that was refused.

## Files from your Mac

This port has no Secure Enclave and no factory certificate, so opening protected App Store apps and iCloud's push
messages need credentials from **your own** Mac. Signing in does not.

> [!WARNING]
> Never share `enrollment.snapshot` or `apns_identity.p12`. Credentials used by several people can get the account locked.

## 1. On your Mac

1. Be signed in to your Apple ID and the App Store; download any free app once to check it.
2. For `apns_identity.p12`, System Integrity Protection must be off (`csrutil disable`) and `hackintosh-kit` must lie beside this
   repository. Without it, pass `--skip-apns`.
3. Run:

   ```bash
   bash tools/ios-hyper/appleid/export_appleid_creds_mac.sh
   ```

The files are written to `~/.config/hakios/appleid/`, readable by you only.

## 2. On the build machine (Linux or WSL)

Copy the files over, then:

```bash
bash tools/ios-hyper/appleid/setup_appleid_credentials.sh \
  --enrollment /path/to/enrollment.snapshot \
  --apns-p12 /path/to/apns_identity.p12
```

It checks them and writes their paths to `ios-hyper.conf`, which Git ignores.

## 3. Build and install

```bash
ONLY=small ./ios-hyper-build.sh && ONLY=boot ./ios-hyper-build.sh
```

Then write `build/ios-hyper/out/boot_b-avb.img` to `boot_b`.

## Good to know

- Try a spare Apple ID first.
- Leave Find My off.
- Full iCloud Photos or a device backup restore is not recommended.
