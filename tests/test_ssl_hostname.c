// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression test for TLS hostname verification when the client connects to
 * an IP address. DNS matching must not accept a certificate whose DNS SAN is
 * merely the textual form of that address, and a certificate that identifies
 * the host with an iPAddress SAN must be accepted. */

#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/ssl_socket.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
int main(void) { return 0; }
#else

#include <arpa/inet.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* Self-signed test certificates. Each one is also its own trust anchor. */
static const char IP_SAN_CERT[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDKjCCAhKgAwIBAgIUPs4quLHiq9o2jf/WvRyIwtGMDX4wDQYJKoZIhvcNAQEL\n"
    "BQAwHDEaMBgGA1UEAwwRcmFiYml0bXEtYy1pcC1zYW4wHhcNMjYxMjMxMDgxNTIy\n"
    "WhcNMzYxMjI4MDgxNTIyWjAcMRowGAYDVQQDDBFyYWJiaXRtcS1jLWlwLXNhbjCC\n"
    "ASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBAL47Hqoi2a5aFlMs1GVA6Bs2\n"
    "ofc/8eO2DiWtf7Kb51734P75R9KE1hg0WEa/hQbyf3aohyPk/sShSiddlFeaHYli\n"
    "PjUJ8cecO8CiORy7hG5dJ4dQsZsLM6AfhVQKWUp/k++C6Qjx7Z/3PuAw6jxDLh9T\n"
    "k1MEEeFu5Ro22EX7ctPtOmXuErq0ZilSW5a9ODsmAKq5/HAONLlbJpbaPDwYFZ9a\n"
    "7dX9xWs/mTX5UHie9vbYEtz721fKUcSb4Rqe15QpHdRXy0HqJ2wgUZ3FLLYNhUKp\n"
    "MyRugFaCwWw3/5hQ6TaxYNDSOOwR3LG7QJk5yeVyXRz4CfiwcMhbEhpT3STT9e8C\n"
    "AwEAAaNkMGIwHQYDVR0OBBYEFAFN5Avkc25hQjzN7Rdgw4MZZ3McMB8GA1UdIwQY\n"
    "MBaAFAFN5Avkc25hQjzN7Rdgw4MZZ3McMA8GA1UdEQQIMAaHBH8AAAEwDwYDVR0T\n"
    "AQH/BAUwAwEB/zANBgkqhkiG9w0BAQsFAAOCAQEADuKEjGVmyksZsr3AuyHvXNGS\n"
    "ODo4IQCKMWIum5A0LkF6iSt4X3sFK0GlpFPyBgmiLi4JSQ2HJ5UIcVSCyMKZCAwn\n"
    "mz2MePqK/64cuzH9IAxlU4CsZ50TnUs+6SAcJf+99eSw44e8orVPoqeNBGPrGZ+N\n"
    "dBh87DvpIMchOjsSiydqqWGiabmNTaV/DAfvHB+MhJXk+q50U52uayqynw2564l5\n"
    "pLQSdUyUErAQRb0wzqFpNy1LSU1L8pz0C6FHdQlMCp49EG45FMMeZRyc/sSIlCih\n"
    "p6aLMuBhbIDzbki5vO+3C2uSm6DcLW6tm90uCHIOwGJ77unz17xIiXgOhQ1QnQ==\n"
    "-----END CERTIFICATE-----\n";

static const char IP_SAN_KEY[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQC+Ox6qItmuWhZT\n"
    "LNRlQOgbNqH3P/Hjtg4lrX+ym+de9+D++UfShNYYNFhGv4UG8n92qIcj5P7EoUon\n"
    "XZRXmh2JYj41CfHHnDvAojkcu4RuXSeHULGbCzOgH4VUCllKf5PvgukI8e2f9z7g\n"
    "MOo8Qy4fU5NTBBHhbuUaNthF+3LT7Tpl7hK6tGYpUluWvTg7JgCqufxwDjS5WyaW\n"
    "2jw8GBWfWu3V/cVrP5k1+VB4nvb22BLc+9tXylHEm+EanteUKR3UV8tB6idsIFGd\n"
    "xSy2DYVCqTMkboBWgsFsN/+YUOk2sWDQ0jjsEdyxu0CZOcnlcl0c+An4sHDIWxIa\n"
    "U90k0/XvAgMBAAECggEAA+WVIroVCHfK9kg4T5ytRIVxeu2h6F692nK7524/Jphg\n"
    "UQjNOlhDRHqqBkT9Fh/YkZcxMYCK4X9GVBkcJVFAYqSTDqYWAFdIeBE6p0aGF3as\n"
    "DR8PjFQF6jVLF2Yg3yBO6PyfBnJiQkEf1hraaYKcysJ9BZnTPfF2GvvdoU1d1E6C\n"
    "MIGySv8otYAc3ZlhmoevGX69pxjnylyJzhNkcKcjYE4tIB9g3fpHT8Ng9vttPKho\n"
    "9O7Lk0VpSKYx3jzc3+VOrYW1Jx+LJ+xISaXpJy9D7G/VZayo0qn5nzA/1Zru21U8\n"
    "QpjJqJnefNBz1enp1TpmPtARSIrT7jr2WTkW8PJutQKBgQDr9prrVjP2mODGOX6b\n"
    "OsMfVo1/BVi/nS48GEyG5wmVuytmqRa7it/6CPZPm98R0zVS872Auprg8mY1eRPC\n"
    "rYoL/msiwy2GPlC5KfYT7wViUH/hqMsL5U2Hw9Mw5HP2AkqmpzWC/yxCaH+v8GeM\n"
    "8CtTEa4EOiiJ6Nb6FljjC6D1YwKBgQDOYmE1LkKEmt7HSMs1MDHAyD0NOirZE1dQ\n"
    "A7ZSc41NXpkWa9RB92tLQ8NFD2XxhJK1vT3gLdNT0yrMQHBEtuoXflMewSeNi1sL\n"
    "WxOv+cVHhQnKeT58S0ygHze0grWs4pP/go835rG35zrefHBFs+wV6/TciNSoyvEn\n"
    "I9ZVVg2ZBQKBgQDohXFx+Ndp6IqPK3b0drpytjLm+ZjT8YrvEy7OPPt3/iItnvBU\n"
    "zOwbkxtNpZbzFMNWQ/P412npw1Qu22o6jBId8Y8XiWfiAqQ/Yvcn+4C9uf/amh/E\n"
    "UCjPYYxKgMU4pldz1A/qT5QIuLsi3+7atoyq5iAp8DmkdLrrZHwg+IObawKBgFho\n"
    "mE+Zs3DujsQ7kKEGNinpHQ4Pfs9ik6J5FJ8ZVMxx245ZPqHLhTDGpF1vDTJ6ogYs\n"
    "PNdNiht8d/brG6yz1m+d86lXAMSHj8a7iyF1E2dhvCH58iR4dSiadthircSTguaP\n"
    "XR6LOlIXQYaRM98IBfgWDdxy2PY9iTRFC8mehVCpAoGAEYk9TR1gdJ8eyYaofd/H\n"
    "E5R924S01sS8kVmHyHfG4Yud0UceEDQDIYc+lOVN8+Lp3+Pn2npCol0vzvx7orCB\n"
    "S6mCObF44BvZz/PaR1JJ1m30AUURkxRoDlyxPvQCiAr/lTtMWmF5wTq0+TU8aEqP\n"
    "NHN28X9f9sS0MWl6zLhAmcQ=\n"
    "-----END PRIVATE KEY-----\n";

static const char DNS_IP_CERT[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDLzCCAhegAwIBAgIUbBT658JILJn13hHj4DI4huIS3DowDQYJKoZIhvcNAQEL\n"
    "BQAwHDEaMBgGA1UEAwwRcmFiYml0bXEtYy1kbnMtaXAwHhcNMjYxMjMxMDgxNTIy\n"
    "WhcNMzYxMjI4MDgxNTIyWjAcMRowGAYDVQQDDBFyYWJiaXRtcS1jLWRucy1pcDCC\n"
    "ASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBALMbAKUwPCgE8Fl9sK3xNGwo\n"
    "AVR3l23QxlBMeovZCYPYkqw0vyTL4es/MBLGVWuDJu3r/LmI0N559YQQvoGqL7q4\n"
    "tEvwj5luc4vPb0Lv7Pk/qAYDz7wDHR6ouCnHBmvIohRe+Y3hD0rg0M/aHewojf97\n"
    "Iks63DL3tSG+XJp8gapabIEKyxDyQl+FNzuPbpuvf1BNtHku7P1duTE0XeBV3vuT\n"
    "PZoqEQJ3VUPzI2FqNk1GCP1JVRURuX2yDlowSj1k06830Q/wydlPb65cpQDW/Kcv\n"
    "BSBkD2UZ7Az8t92CCiPVkdusjkhA1zz/ph0SBR0PehmCs93ffCv/gRWeL1ORNJMC\n"
    "AwEAAaNpMGcwHQYDVR0OBBYEFJS4z7z3Nq/t5EqpvtnTjH/LpBZEMB8GA1UdIwQY\n"
    "MBaAFJS4z7z3Nq/t5EqpvtnTjH/LpBZEMBQGA1UdEQQNMAuCCTEyNy4wLjAuMTAP\n"
    "BgNVHRMBAf8EBTADAQH/MA0GCSqGSIb3DQEBCwUAA4IBAQA6cxJjsWP6293FfnHJ\n"
    "abP+8h563aDKVTJZ+lV/kd6N7FWr4UtFUy2VA3WoxW7qcyWHpp3GaJsFK6aHbqjV\n"
    "41UBPAuE2tOBHp6CrZYIY992dqh5ymAew8PwatrghZaARSWCQ+toUruvXqqcSVax\n"
    "j3oEZ8y0XGAiNl1daZRHdcG39YuJZvAM2h/qzGiODRTQqsb7gF2Ncwz9lRTN59Mr\n"
    "OVorOxmpSLs4cBWfrm6Qvy9GpgIXdN7aWQ+kO2RSJsaVZjL37WRvJbEbo2abjUkE\n"
    "AzB33lxjGlxs/Ss4gSYel0I+SGNzBdNpSpKEloHWalfG07fIexYD0MohaoPEX86j\n"
    "AMJW\n"
    "-----END CERTIFICATE-----\n";

static const char DNS_IP_KEY[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCzGwClMDwoBPBZ\n"
    "fbCt8TRsKAFUd5dt0MZQTHqL2QmD2JKsNL8ky+HrPzASxlVrgybt6/y5iNDeefWE\n"
    "EL6Bqi+6uLRL8I+ZbnOLz29C7+z5P6gGA8+8Ax0eqLgpxwZryKIUXvmN4Q9K4NDP\n"
    "2h3sKI3/eyJLOtwy97UhvlyafIGqWmyBCssQ8kJfhTc7j26br39QTbR5Luz9Xbkx\n"
    "NF3gVd77kz2aKhECd1VD8yNhajZNRgj9SVUVEbl9sg5aMEo9ZNOvN9EP8MnZT2+u\n"
    "XKUA1vynLwUgZA9lGewM/Lfdggoj1ZHbrI5IQNc8/6YdEgUdD3oZgrPd33wr/4EV\n"
    "ni9TkTSTAgMBAAECggEAUl2AGfdJKtQ+ncEGD6/lfjmVhv0qV9eTY5kQICDy1b2y\n"
    "kdv97ROPtQoNdwzbeoJJVE/anI4VE8K9S/sRSPr1USagz2109EfNfkWqMnu4nFUQ\n"
    "VZfKH/nEmfVYH+pFgyq0kq6sj/koebRSgsuZSCHMT2mWd0c9vXiZxUdQOcE5Nhfy\n"
    "sDsVp0KXl+Nd8WEXO8PwNhG9cJv9CBU2xww3pRD7/P75KJOQPy2qOAo+pl215rST\n"
    "vdGhZ4B55OmCRvDI4Tk6aU4hbUu6vpKzGVngXK0Y2oNwJuRthoFfYYXX787gcEwm\n"
    "HE0jBFDAWgDOrPMCwTxtQK/g32YQosrQw4vtaTK4kQKBgQDpemJexs++yJd/+fWS\n"
    "UpjM84HCqKyHB0o5v8Wnvv3nMzFMz/POtPdgbzviDu2Z5D2LQmjbYI5nx0ii/VPr\n"
    "/LGUl/XEWOKcny0ycdfLeGdCQm+l9CLK+XoYpLjO9CscDMbqveTHzqComFsfMi+F\n"
    "1eFkzQJrgj16ep1Cy2X7rEWAowKBgQDEYeqY8LPQz0zVnLVqGaxLm+vOUrZKun35\n"
    "CMBA26giitSM6DlaNABQ7TnWf83Xm0R/j7TizT6eoLOfVZ1j2sLnelzfQ37tYON9\n"
    "3zlX/RuVyYYGzS8QqGaOIDqfMJKlViJCDKq37NIXm/KWIe79g/q4J9XK3Qy9Oi6U\n"
    "5JPJJQmLUQKBgQDmbMq5Dy3o9L/Qpjke+DWl0I24OBBOE3vGEuZX779WdsepL3NI\n"
    "BoI+wokvSdxljUTQM/KY0Gq7MYsWkT5KIVKBfJgp+C9utAo/Ruva/DGsyzS1bIUK\n"
    "Hb3KpIdgeMozHMkU0+T+7YbR3cvQtg8A311bxpkk0Z0rS+f5DBTSleriUQKBgD4X\n"
    "O2ZpzGC7+m4boxxNy7UIMnFEo5BTEJtZkfevu6RYQsXecqu7f1IW/097jyiZVfoD\n"
    "BM0k2aSr6L77Ac1dkHxBqvWIUKxbEvJsTqQsSbl9QxwJadUZeXt8YyyL3gHajvBV\n"
    "MvD+NpryWqvvRLHxNadeKPGAHJQDvlCjSLqzNCZRAoGANNkJfQWXlZnmhw7KP8fh\n"
    "sbS3pjDTT+SHJOhvMJDbrYHuXHCrrOm9railN2FYClKnHvxF/TbKzvCZeU92Yf5c\n"
    "y1sJc+SZo37SZCpmXO7UFjdec9SeOnO6nqhqf9c/4uqQcpfmIjbLeNYt1n5DXwdh\n"
    "6aScwgEHU+rDPvTZ4Z183IE=\n"
    "-----END PRIVATE KEY-----\n";

static const char LOCALHOST_CERT[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDHzCCAgegAwIBAgIUMEiO1w7z/ScmIK+2fTPDC47sg2gwDQYJKoZIhvcNAQEL\n"
    "BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MTIzMTA4MTUyMloXDTM2MTIy\n"
    "ODA4MTUyMlowFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF\n"
    "AAOCAQ8AMIIBCgKCAQEAxDRhiOrhbgV7FrVQjewt3AZpdn9hk6ljnxfvE4o7DRwN\n"
    "IcgFaludIw2jVFcW8JPNMY5cKcAZwk5yuLrlqOYjfRDooEa2LVxXZjGlmFpUcV4h\n"
    "BJfhC9td5vOGruFOtr4UlFjqECIEr054j5gA32bsBv17FDFCzGMcXzoS1YzsMpDG\n"
    "0qp2o7NSWKzyXU9KKNDTglEs/aqVqd8fZ7UxGZUMo/jDoKOMRZWECyCj6LBlsHVb\n"
    "+S7qn1h4lyrtpmQvy7BH4+Egi4yRA9+A7hKPAce+js2RxH9Dp3WFhjgoBd2srVCv\n"
    "COIInrKF8OCVE9yCWksfQEro+pGr6gejQouMErn0ywIDAQABo2kwZzAdBgNVHQ4E\n"
    "FgQUo00arpzqFSxYy3SyWKS/u/7bjGYwHwYDVR0jBBgwFoAUo00arpzqFSxYy3Sy\n"
    "WKS/u/7bjGYwFAYDVR0RBA0wC4IJbG9jYWxob3N0MA8GA1UdEwEB/wQFMAMBAf8w\n"
    "DQYJKoZIhvcNAQELBQADggEBAGyxtvUfBQWSNQSx/YlTI3KnLjO/Wm9CQf+VDwP8\n"
    "VKI/RMkZczETdmSsJKEPbWV0XNgXBwEjCBnArVJDKiBB9vnwC7YqoAVACJlB4bD8\n"
    "+fuY1V5yk0ULSAr76Yaz4ucmEIB6XrmY1kOzgI25LMmlOZhX6tecXukajK7i0jsF\n"
    "11KgZCWzXb4/TJzv0HBxA5LD6vJ5Y6M9mJhnpdMGn8aTGRzBEym0thOES1TPjZZF\n"
    "khsgrPjVYMULErmEShnkBz91dF/GF7iNrRlbAfDgmyMm/vYNFwJI+mKf/iHcRjxg\n"
    "SpokVndCjjWP/BeCKlq6T6R+lhsTfeLc7YA3rWfXCfqX7Pc=\n"
    "-----END CERTIFICATE-----\n";

static const char LOCALHOST_KEY[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQDENGGI6uFuBXsW\n"
    "tVCN7C3cBml2f2GTqWOfF+8TijsNHA0hyAVqW50jDaNUVxbwk80xjlwpwBnCTnK4\n"
    "uuWo5iN9EOigRrYtXFdmMaWYWlRxXiEEl+EL213m84au4U62vhSUWOoQIgSvTniP\n"
    "mADfZuwG/XsUMULMYxxfOhLVjOwykMbSqnajs1JYrPJdT0oo0NOCUSz9qpWp3x9n\n"
    "tTEZlQyj+MOgo4xFlYQLIKPosGWwdVv5LuqfWHiXKu2mZC/LsEfj4SCLjJED34Du\n"
    "Eo8Bx76OzZHEf0OndYWGOCgF3aytUK8I4giesoXw4JUT3IJaSx9ASuj6kavqB6NC\n"
    "i4wSufTLAgMBAAECggEAE2jHzJweYIcRRfikzI1fJ1jJCQxmh417tJV7tJf5lH1A\n"
    "Z/rvXOCi5atSi3mGuZYyzSKzR6a1xaIuDiE1ro9/AOnHIXKCphpwQ5nzXY7Is2L8\n"
    "6tqSzDH6EuqSBG3MdB55+bI8DAwuy3V8pAkvmOoHvP9JXtYqsKkN+aD3Plc6VxwN\n"
    "R3wiJgQIxzzRrQ2BUDxhtIk32cqKS39dcudoIh0XI/9KGN1RxuOBXDHFh0KCSnOc\n"
    "38T7Y/RKUOv7VOLLEVjXZWVWX6GB8cM5GTsDSyGJM4VfGEpkk/JENmVUHDqsn959\n"
    "oa148PQCiGbaGiQcOuH2tgXLIWyIeV8CLIXBJgnobQKBgQDrUQDozJoTq7etfRwe\n"
    "YcTLy2tG4z6HBv3M4fMEvYIltVC53YVc15g5/EPswCuBmUnySEY7mALJKzSjYZzE\n"
    "ei1qKGRZVk2xRWjBOr4YOgob5z8gqpzZ+EiWSnQkDVaRmIfSsmVOLNWki6lHHNdM\n"
    "fQ3/rttuI3zqUl+eh75E3otJFQKBgQDVc0yTsrlW3s5xlilTBki6+ZZ7ZxjE9XXt\n"
    "P251qo7u+JBUQTI7gSEggN5l5J608doJi49dWkGwCC/MoGxPyK+pNkhKGgYq+b8u\n"
    "CQZ06y4t+aIzTeirjFPypjUgHAjzdFM8YF408vyg4kaIfcfaVyqldkm+fFqAKpt/\n"
    "1dwa9Cv+XwKBgQC7N4Y+sVHAZrVK/Sfa8DQvY9ck3fVIXoKceAPt+IxMTfY8+gZ5\n"
    "uDmvoIm2GapDgN65OVFPZoCI5qwJdMbR9tadCCfWf/huGmfenErTYZHbY17xMWx7\n"
    "arLth6zhZg9C5RTix/YbfUY4lLkID+UnQLNbghWoiel/UCwtJ5h0mI4+hQKBgHzk\n"
    "4RrPCcl9x1gJIBb3Z1kYL2f3dDPS2HTAl9Z7vPSxNmpGV6kfro2BOiBuvDpuBUFu\n"
    "iq154VOqBqX5/EZWzAn7vCK3xYIh7i52k3OYJMY7+h+A57JxArHJdO5b2RTyrL14\n"
    "OcdLomxU2iaFSopEVKzKYO33f1DdHW2YahjPZGqLAoGBAIcF20zUyBx3i4+PH2Md\n"
    "pjfydqWJ7b3XAcPdDnzqXwLl6v4GcWRCDT1rT9/US5hRwiGbg0aef5OB713XRCS6\n"
    "uFiWL+uNZnJCLK2Mofi5EvZWLlzAWLrAB0/R+b0Dt8Kn9ZIVFd3aw7OF5j1t65LW\n"
    "5lUtmpWfkBJfHM3sm4jFc7XW\n"
    "-----END PRIVATE KEY-----\n";

static void die(const char *msg) {
  fprintf(stderr, "%s\n", msg);
  abort();
}

static void write_file(const char *path, const char *contents) {
  FILE *fp = fopen(path, "w");
  if (fp == NULL) {
    die("failed to write temp pem");
  }
  if (fputs(contents, fp) < 0) {
    die("failed to write temp pem contents");
  }
  fclose(fp);
}

static void materialize_pem(const char *dir, const char *name, const char *cert,
                            const char *key, char *cert_path, char *key_path,
                            size_t path_len) {
  int n;

  n = snprintf(cert_path, path_len, "%s/%s.crt", dir, name);
  if (n < 0 || (size_t)n >= path_len) {
    die("cert path too long");
  }
  n = snprintf(key_path, path_len, "%s/%s.key", dir, name);
  if (n < 0 || (size_t)n >= path_len) {
    die("key path too long");
  }
  write_file(cert_path, cert);
  write_file(key_path, key);
}

static int listen_local(int *port_out) {
  int fd;
  struct sockaddr_in addr;
  socklen_t addrlen = sizeof(addr);

  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(fd, 1) != 0 ||
      getsockname(fd, (struct sockaddr *)&addr, &addrlen) != 0) {
    close(fd);
    return -1;
  }
  *port_out = ntohs(addr.sin_port);
  return fd;
}

static void tls_server(int listen_fd, const char *cert, const char *key) {
  SSL_CTX *ctx;
  int fd;
  SSL *ssl;

  ctx = SSL_CTX_new(TLS_server_method());
  if (ctx == NULL ||
      SSL_CTX_use_certificate_file(ctx, cert, SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1) {
    _exit(2);
  }

  fd = accept(listen_fd, NULL, NULL);
  if (fd < 0) {
    _exit(2);
  }
  ssl = SSL_new(ctx);
  if (ssl == NULL) {
    _exit(2);
  }
  SSL_set_fd(ssl, fd);
  SSL_accept(ssl);
  SSL_shutdown(ssl);
  SSL_free(ssl);
  close(fd);
  SSL_CTX_free(ctx);
  _exit(0);
}

static int try_open(const char *host, int port, const char *cacert) {
  amqp_connection_state_t conn = amqp_new_connection();
  amqp_socket_t *sock;
  int rc;

  if (conn == NULL) {
    die("amqp_new_connection failed");
  }
  sock = amqp_ssl_socket_new(conn);
  if (sock == NULL) {
    die("amqp_ssl_socket_new failed");
  }
  if (amqp_ssl_socket_set_cacert(sock, cacert) != AMQP_STATUS_OK) {
    die("amqp_ssl_socket_set_cacert failed");
  }
  rc = amqp_socket_open(sock, host, port);
  amqp_destroy_connection(conn);
  return rc;
}

static void expect_open(const char *label, const char *host, const char *cert,
                        const char *key, int expect_ok) {
  int listen_fd;
  int port;
  pid_t pid;
  int rc;
  int status;

  listen_fd = listen_local(&port);
  if (listen_fd < 0) {
    die("failed to listen on loopback");
  }

  pid = fork();
  if (pid < 0) {
    die("fork failed");
  }
  if (pid == 0) {
    tls_server(listen_fd, cert, key);
  }
  close(listen_fd);

  rc = try_open(host, port, cert);
  waitpid(pid, &status, 0);

  if (expect_ok) {
    if (rc != AMQP_STATUS_OK) {
      fprintf(stderr, "%s: expected success, got %d (%s)\n", label, rc,
              amqp_error_string2(rc));
      abort();
    }
  } else if (rc != AMQP_STATUS_SSL_HOSTNAME_VERIFY_FAILED) {
    fprintf(stderr, "%s: expected hostname verification failure, got %d (%s)\n",
            label, rc, amqp_error_string2(rc));
    abort();
  }
}

int main(void) {
  char dir[] = "/tmp/rabbitmq-c-ssl-hostname-XXXXXX";
  char ip_cert[256], ip_key[256];
  char dnsip_cert[256], dnsip_key[256];
  char local_cert[256], local_key[256];

  if (mkdtemp(dir) == NULL) {
    die("mkdtemp failed");
  }

  materialize_pem(dir, "ipsan", IP_SAN_CERT, IP_SAN_KEY, ip_cert, ip_key,
                  sizeof(ip_cert));
  materialize_pem(dir, "dnsip", DNS_IP_CERT, DNS_IP_KEY, dnsip_cert, dnsip_key,
                  sizeof(dnsip_cert));
  materialize_pem(dir, "localhost", LOCALHOST_CERT, LOCALHOST_KEY, local_cert,
                  local_key, sizeof(local_cert));

  expect_open("ip address with iPAddress SAN", "127.0.0.1", ip_cert, ip_key, 1);
  expect_open("ip address with DNS SAN of the same text", "127.0.0.1",
              dnsip_cert, dnsip_key, 0);
  expect_open("dns hostname still matches DNS SAN", "localhost", local_cert,
              local_key, 1);

  printf("ssl hostname tests passed\n");
  return 0;
}

#endif
