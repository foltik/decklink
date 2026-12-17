{
  description = "Open-source driver for Blackmagic DeckLink Quad HDMI Recorder";

  # Pin the nixpkgs revision of the system the module is loaded on, so the kernel matches.
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/89ea488fc4f6334a3e04cc3a603f84bdfac7e67a";

  outputs = { self, nixpkgs }:
    let
      pkgs = nixpkgs.legacyPackages.x86_64-linux;
      kernel = pkgs.linuxPackages.kernel;
    in {
      devShells.x86_64-linux.default = pkgs.mkShell {
        nativeBuildInputs = kernel.moduleBuildDependencies ++ [ pkgs.gnumake pkgs.v4l-utils pkgs.alsa-utils pkgs.ffmpeg pkgs.pciutils pkgs.trace-cmd pkgs.python3 pkgs.gdb pkgs.strace pkgs.gst_all_1.gstreamer pkgs.gst_all_1.gst-plugins-base pkgs.gst_all_1.gst-plugins-good ];
        KDIR = "${kernel.dev}/lib/modules/${kernel.modDirVersion}/build";
      };
    };
}
