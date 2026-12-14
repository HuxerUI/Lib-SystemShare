// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "SystemShare",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "SystemShare",
            targets: ["SystemShare"]
        ),
    ],
    targets: [
        .target(name: "SystemShare"),
    ]
)
