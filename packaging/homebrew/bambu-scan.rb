cask "bambu-scan" do
  version "0.1.1"
  sha256 "8d029a134780d35f40ed985ab3067b3c7f758a5189c6be5902bfeb935a9f4c5e"

  url "https://github.com/Zhujingxi/bambu-scan-macport/releases/download/v#{version}/BambuScan-#{version}-arm64.dmg"
  name "Bambu Scan (macport)"
  desc "macOS Apple Silicon port of Bambu Lab S1 3D scanner software via Metal 3"
  homepage "https://github.com/Zhujingxi/bambu-scan-macport"

  depends_on arch: :arm64
  depends_on macos: ">= :sonoma"

  app "Bambu Scan (macport).app"

  caveats <<~EOS
    Bambu Scan for macOS requires:
      1. Rosetta 2 (if not installed, the app offers one-click installation on first launch,
         or run: softwareupdate --install-rosetta --agree-to-license).
      2. The official Windows Bambu Scan installer (Bambu_Scan_01.00.00.50_public_win64.exe),
         which is NOT bundled. On first launch, Bambu Scan prompts you to download it from
         Bambu Lab and manually select the local .exe installer to import cleanly into your
         user Application Support data.
  EOS

  zap trash: [
    "~/Library/Application Support/BambuScan",
    "~/Library/Caches/io.github.bambus1.macport",
  ]
end
