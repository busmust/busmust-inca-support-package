@{
    Builds = @(
        @{ Project = 'BMJ2534'; x86 = 'BMJ25332.dll'; x64 = 'BMJ2534.dll' }
        @{ Project = 'BMJ2534Endpoint'; x86 = 'BMJ2534Endpoint.dll'; x64 = 'BMJ2534Endpoint.dll' }
        @{ Project = 'BMJ2534V0500'; x86 = 'BMJ2534V0500_32.dll'; x64 = 'BMJ2534V0500_64.dll' }
        @{ Project = 'BMJ2534Config'; x86 = 'BMJ2534Config.exe'; x64 = 'BMJ2534Config.exe' }
    )
    ConfigApplication = 'BMJ2534Config.exe'
    RuntimeDependencies = @('BMAPI.dll')
    # Direct clients use these filenames independently of provider registration.
    DirectLoadProjects = @('BMJ2534')
    Providers = @{
        '04.04' = @{
            Name = 'BUSMUST - BMJ2534'
            Library = 'BMJ2534Endpoint'
            Backend = 'BMJ2534V0500'
            Dependencies = @('BMJ2534V0500')
            Capabilities = @{
                CAN = 1; ISO15765 = 1; CAN_FD_PS = 0x1000D; ISO15765_FD_PS = 0x1000C
                J1850PWM = 0; J1850VPW = 0; ISO9141 = 0; ISO14230 = 0
                SCI_A_ENGINE = 0; SCI_A_TRANS = 0; SCI_B_ENGINE = 0; SCI_B_TRANS = 0
            }
        }
        '05.00' = @{
            Name = 'BUSMUST - BMJ2534 05.00'
            Library = 'BMJ2534V0500'
            Dependencies = @()
            Adapter = 'queue-v1'
            Capabilities = @{ CAN = 1; FD_CAN = 1; ISO15765 = 1 }
        }
    }
}
