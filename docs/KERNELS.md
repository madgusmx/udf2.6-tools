# Kernels the module builds on

Made by `scripts/check-kernels.sh`, which finds the kernels that exist, gets
their headers and builds the module against each, warnings counted as errors.
Building is all this table says; what was loaded and tested is in the README.

| Kernel | Version | Compiler |
|--------|---------|----------|
| 5.10 | 5.10.0-051000-generic | gcc-13 |
| 5.10.200 | 5.10.200-0510200-generic | gcc-13 |
| 5.11 | 5.11.0-051100-generic | gcc-13 |
| 5.12 | 5.12.0-051200-generic | gcc-13 |
| 5.13 | 5.13.0-051300-generic | gcc-13 |
| 5.14 | 5.14.0-051400-generic | gcc-13 |
| 5.15 | 5.15.0-051500-generic | gcc-13 |
| 5.16 | 5.16.0-051600-generic | gcc-13 |
| 5.17 | 5.17.0-051700-generic | gcc-13 |
| 5.18 | 5.18.0-051800-generic | gcc-13 |
| 5.19 | 5.19.0-051900-generic | gcc-13 |
| 6.0 | 6.0.0-060000-generic | gcc-13 |
| 6.1 | 6.1.0-060100-generic | gcc-13 |
| 6.1.193 | 6.1.193-0601193-generic | gcc-13 |
| 6.2 | 6.2.0-060200-generic | gcc-13 |
| 6.3 | 6.3.0-060300-generic | gcc-13 |
| 6.4 | 6.4.0-060400-generic | gcc-13 |
| 6.5 | 6.5.0-060500-generic | gcc-13 |
| 6.5.11 | 6.5.11-060511-generic | gcc-13 |
| 6.6 | 6.6.0-060600-generic | gcc-13 |
| 6.6.164 | 6.6.164-0606164-generic | gcc-13 |
| 6.7 | 6.7.0-060700-generic | gcc-13 |
| 6.7.10 | 6.7.10-060710-generic | gcc-13 |
| 6.8 | 6.8.0-060800-generic | gcc-13 |
| 6.8.12 | 6.8.12-060812-generic | gcc-13 |
| 6.9 | 6.9.0-060900-generic | gcc-14 |
| 6.9.12 | 6.9.12-060912-generic | gcc-14 |
| 6.10 | 6.10.0-061000-generic | gcc-14 |
| 6.10.14 | 6.10.14-061014-generic | gcc-14 |
| 6.11 | 6.11.0-061100-generic | gcc-14 |
| 6.11.11 | 6.11.11-061111-generic | gcc-14 |
| 6.12 | 6.12.0-061200-generic | gcc-14 |
| 6.12.121 | 6.12.121-0612121-generic | gcc-15 |
| 6.13 | 6.13.0-061300-generic | gcc-14 |
| 6.13.12 | 6.13.12-061312-generic | gcc-14 |
| 6.14 | 6.14.0-061400-generic | gcc-14 |
| 6.14.11 | 6.14.11-061411-generic | gcc-14 |
| 6.15 | 6.15.0-061500-generic | gcc-14 |
| 6.15.11 | 6.15.11-061511-generic | gcc-14 |
| 6.16 | 6.16.0-061600-generic | gcc-14 |
| 6.16.12 | 6.16.12-061612-generic | gcc-14 |
| 6.17 | 6.17.0-061700-generic | gcc-14 |
| 6.17.12 | 6.17.12-061712-generic | gcc-15 |
| 6.18 | 6.18.0-061800-generic | gcc-15 |
| 6.18.67 | 6.18.67-061867-generic | gcc-15 |
| 6.19 | 6.19.0-061900-generic | gcc-15 |
| 6.19.14 | 6.19.14-061914-generic | gcc-15 |
| 7.0 | 7.0.0-070000-generic | gcc-15 |
| 7.0.14 | 7.0.14-070014-generic | gcc-15 |
| 7.1 | 7.1.0-070100-generic | gcc-15 |
| 7.1.13 | 7.1.13-070113-generic | gcc-15 |
| 7.2 | 7.2.0-070200-generic | gcc-15 |
| 7.2.15 | 7.2.15-070215-generic | gcc-15 |
| 7.3 | 7.3.0-070300-generic | gcc-15 |
| 7.3.8 | 7.3.8-070308-generic | gcc-15 |
| 7.4-rc6 | 7.4.0-070400rc6-generic | gcc-15 |
| debian-bookworm | 6.1.176 | gcc-13 |
| debian-bullseye | 5.10.223 | gcc-13 |
| debian-experimental | 7.4-amd64 | gcc-16 |
| debian-sid | 7.3.8+deb14-amd64 | gcc-16 |
| debian-trixie | 6.12.117+deb13-amd64 | gcc-14 |
| debian-trixie-backports | 7.3.4+deb13-amd64 | gcc-14 |
| kali-rolling | 7.2.15+kali-amd64 | gcc-16 |
| ubuntu-24.04 | 6.8.0-155-generic | gcc-13 |
| ubuntu-24.04-hwe | 7.0.0-44-generic | gcc-13 |
| ubuntu-26.04 | 7.0.0-48-generic | gcc-15 |
