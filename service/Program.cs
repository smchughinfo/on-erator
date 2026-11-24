using OnEratorService;
using Microsoft.Extensions.Hosting;

var host = Host.CreateDefaultBuilder(args)
    .UseWindowsService(options => options.ServiceName = "ON-erator Service")
    .ConfigureServices(services => services
        .AddSingleton<VideoStreamCoordinator>()
        .AddHostedService<SerialCommandWorker>()
        .AddHostedService<VideoStreamWorker>())
    .Build();

await host.RunAsync();
