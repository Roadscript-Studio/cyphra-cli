for file in glob("examples/*.jpg") {
  info {
    in: file
    protocol: classic
  }
}
