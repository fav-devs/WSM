using WsmManager.Sections;
namespace WsmManager.Pages;

// Devices & Notifications: Devices (Bluetooth, USB, camera, microphone, displays) + Notifications, stacked.
public sealed partial class DevicesNotificationsPage : SectionPage
{
    public DevicesNotificationsPage()
    {
        InitializeComponent();
        Build("Devices & Notifications", useTabs: false, searchable: false,
            new("devices", "Devices", () => new DevicesSection()),
            new("notifications", "Notifications", () => new NotificationsSection()));
    }
}
