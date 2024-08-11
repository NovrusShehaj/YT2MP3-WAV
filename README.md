```markdown
# YouTube to MP3/MP4/WAV Converter

This project provides a tool to convert YouTube videos to MP3, MP4, or WAV files. It includes both a command-line interface (CLI) and an API version.

## Table of Contents

- [Features](#features)
- [Requirements](#requirements)
- [Installation](#installation)
- [Usage](#usage)
  - [CLI Version](#cli-version)
  - [API Version](#api-version)
- [Project Structure](#project-structure)
- [Contributing](#contributing)
- [License](#license)

## Features

- Convert YouTube videos to MP3, MP4, or WAV formats.
- Command-line interface for direct usage.
- API version for integration with other applications.

## Requirements

- C++11 or later
- `youtube-dl`
- `ffmpeg`
- `cpprestsdk`
- `Boost`
- `OpenSSL`

## Installation

### Install Dependencies

On macOS, you can install the required dependencies using Homebrew:

```sh
brew install youtube-dl ffmpeg cpprestsdk boost openssl
```

### Clone the Repository

```sh
git clone https://github.com/yourusername/YT2MP3-WAV.git
cd YT2MP3-WAV
```

### Build the Project

```sh
mkdir build
cd build
cmake ..
make
```

### Set the `DYLD_LIBRARY_PATH`

Make sure to add the following line to either `~/.zshrc` or `~/.bash_profile` with the correct path for the SFML library:

```sh
export DYLD_LIBRARY_PATH=/opt/homebrew/opt/sfml/lib
```

#### For `zsh` (default on macOS):

```sh
source ~/.zshrc
```

#### For `bash`:

```sh
source ~/.bash_profile
```

## Usage

### CLI Version

To use the CLI version, run the following commands:

```sh
./bin/yt2mp3
```

You will be prompted to enter the YouTube URL and the desired output format (mp3, mp4, wav).

### API Version

To use the API version, run the following command:

```sh
./bin/yt2mp3-API
```

The API will start listening on `http://localhost:8080`. You can make GET requests to this endpoint with the `url` and `format` query parameters.

Example:

```sh
curl "http://localhost:8080?url=https://www.youtube.com/watch?v=example&format=mp3"
```

## Project Structure

```
YT2MP3-WAV/
├── CMakeLists.txt
├── MP3/
├── MP4/
├── MKV/
├── README.md
├── YT2MP3.cpp
├── YT2MP3.h
├── build/
├── yt2mp3-API.cpp
├── yt2mp3-API.h
└── yt2mp3/
```

## Contributing

Contributions are welcome! Please open an issue or submit a pull request for any improvements or bug fixes.

## License

This project is licensed under the MIT License. See the LICENSE file for details.
```

### Explanation

- **Features**: Lists the main features of the project.
- **Requirements**: Specifies the requirements to build and run the project.
- **Installation**: Provides step-by-step instructions to install dependencies, clone the repository, build the project, and set the `DYLD_LIBRARY_PATH`.
- **Usage**: Explains how to use both the CLI and API versions of the project.
- **Project Structure**: Describes the directory structure of the project.
- **Contributing**: Encourages contributions and explains how to contribute.
- **License: Specifies the license under which the project is distributed.
