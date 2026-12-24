# Apple ID and App Store credentials

This port has no Secure Enclave and no factory certificate, so signing in to an Apple ID and downloading from the App Store
need credentials from **your own** Mac.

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
