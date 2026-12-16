using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// The disk-space section of the Resources page: the drive macOS lives on and "Free up space" (moved out of the
// General page's Storage card, unchanged). Refreshed each time the section is shown.
public sealed partial class StorageSection : UserControl, ISection
{
    public StorageSection() => InitializeComponent();

    public async void Shown() => await RefreshStorage();
    public void Hidden() { }

    async Task RefreshStorage()
    {
        var r = await Api.Get("/api/system/storage");
        if (r.Offline || r.Json is null) return;
        var s = r.Json;
        StorageCard.Visibility = Visibility.Visible;
        // Only a real drive letter is shown: some wsmd builds report "\\" when the disk's path starts with \\?\.
        var drive = s.S("drive") ?? "";
        bool known = System.Text.RegularExpressions.Regex.IsMatch(drive, "^[A-Za-z]:$");
        var bus = s.S("bus") switch { "nvme" => "NVMe SSD", "usb" => "USB drive", "sata" => "SATA", _ => "" };
        DriveBadge.Text = known ? (bus.Length > 0 ? $"{drive.ToUpperInvariant()} · {bus}" : drive.ToUpperInvariant()) : bus;
        DriveBadge.Visibility = DriveBadge.Text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        bool slow = known && s.B("slow");
        DriveBadge.Tone = slow ? "busy" : "neutral";
        StorageCard.Note(slow ? "On a hard disk: Mac apps start much faster from an SSD." : null);
        // Freeing space rewrites the disk, which would discard restore points: say so while there are any.
        var points = (await Api.Get("/api/snapshots")).Json.A("points").Items().Count();
        ToolTipService.SetToolTip(FreeSpaceButton, points > 0
            ? "Not available while restore points exist: it rewrites the disk and would discard them."
            : "Gives unused space inside macOS back to Windows. Runs the next time no Mac app is open.");
    }
    async void FreeSpace_Click(object s, RoutedEventArgs e) => await Diagnostics.FreeUpSpace();
}
